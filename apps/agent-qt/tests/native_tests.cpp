#include "native.h"
#include "native_project_transfer.h"
#include <QtEndian>
#include <QtTest>
#include <QtWebSockets/QWebSocketServer>
#include <algorithm>
#include <cstdio>
#include <iostream>
namespace Native {
static QString fixtureRoot;
static Object fixtureState() {
  try {
    return parse(read(fixtureRoot + "/fixture.json")).toObject();
  } catch (...) {
    return {};
  }
}
static int fixtureServer() {
  fixtureRoot = qEnvironmentVariable("CODEXER_NATIVE_FIXTURE");
  std::string line;
  while (std::getline(std::cin, line)) {
    Object request;
    try {
      request = parse(QByteArray::fromStdString(line)).toObject();
    } catch (...) {
      continue;
    }
    auto state = fixtureState();
    auto method = request["method"].toString();
    if (method == state["delayedMethod"].toString())
      QThread::msleep(state["delayMs"].toInt());
    if (!request.contains("id"))
      continue;
    QFile log(fixtureRoot + "/requests.jsonl");
    if (log.open(QIODevice::Append)) {
      log.write(json(request) + '\n');
      log.close();
    }
    Object result, response{{"id", request["id"]}};
    if (method == "thread/read")
      result["thread"] = state["thread"];
    if (method == "thread/turns/list")
      result = {{"data", state["turns"].toArray()},
                {"nextCursor", QJsonValue::Null}};
    if (method == "project/list")
      result = {{"data", state["projects"].toArray()},
                {"nextCursor", QJsonValue::Null}};
    if (method == "thread/list")
      result = {{"data", state.contains("threadList")
                             ? state["threadList"].toArray()
                         : request["params"].toObject()["archived"].toBool()
                             ? Array{}
                             : Array{state["thread"]}},
                {"nextCursor", QJsonValue::Null}};
    if (method == "thread/items/list")
      result = {{"data", state["itemEntries"].toArray()},
                {"nextCursor", QJsonValue::Null}};
    if (method == "thread/settings/update") {
      if (state["rejectSettings"].toBool())
        response["error"] = Object{{"message", "settings rejected"}};
      else if (!state["omitSettingsAck"].toBool())
        result = {{"threadSettings", request["params"]}};
    }
    if (method == "project/create") {
      auto project = request["params"].toObject();
      project["id"] = "created-project";
      auto projects = state["projects"].toArray();
      projects.append(project);
      state["projects"] = projects;
      save(fixtureRoot + "/fixture.json", json(state));
      result["project"] = project;
    }
    if (method == "project/delete") {
      auto projects = state["projects"].toArray();
      for (int i = projects.size() - 1; i >= 0; --i)
        if (projects[i].toObject()["id"] ==
            request["params"].toObject()["projectId"])
          projects.removeAt(i);
      state["projects"] = projects;
      save(fixtureRoot + "/fixture.json", json(state));
    }
    if (method == "model/list") {
      Object model{{"model", "synthetic-model"},
                   {"displayName", "Synthetic"},
                   {"defaultReasoningEffort", "medium"},
                   {"supportedReasoningEfforts",
                    Array{Object{{"reasoningEffort", "medium"}},
                          Object{{"reasoningEffort", "high"}}}}};
      result = {{"data", Array{model}}, {"nextCursor", QJsonValue::Null}};
    }
    if (method == "thread/resume") {
      if (state["rejectWriter"].toBool())
        response["error"] = Object{
            {"message", "thread synthetic already has an active writer"}};
      else
        result = state["resume"].toObject();
    }
    if (method == "thread/start") {
      const int count = state["startCount"].toInt() + 1;
      state["startCount"] = count;
      result = state["resume"].toObject();
      auto thread = state["thread"].toObject();
      thread["id"] = "created-thread-" + QString::number(count);
      result["thread"] = thread;
      save(fixtureRoot + "/fixture.json", json(state));
    }
    if (method == "thread/fork") {
      result = state["resume"].toObject();
      auto fork = state["thread"].toObject(); fork["id"] = "edit-fork";
      result["thread"] = fork;
      if (state.contains("forkSandbox")) result["sandbox"] = state["forkSandbox"];
    }
    if (method == "thread/revert" && state["rejectRevert"].toBool())
      response["error"] = Object{{"message", "revert unavailable"}};
    if (method == "turn/start") {
      if (state["disconnectOnStart"].toBool())
        return 0;
      if (state["completeEarly"].toBool()) {
        if (state["startEarly"].toBool())
          std::cout << json(Object{{"method", "turn/started"},
                           {"params", Object{{"threadId", "thread-test"},
                             {"turn", Object{{"id", "turn-new"}}}}}}).constData()
                    << '\n' << std::flush;
        Object event{{"method", "turn/completed"},
                     {"params", Object{{"threadId", "thread-test"},
                                       {"turn", Object{{"id", "turn-new"}}}}}};
        std::cout << json(event).constData() << '\n' << std::flush;
      }
      result = {{"turn", Object{{"id", "turn-new"}}}};
    }
    if (method == "turn/steer")
      result = {{"turnId", request["params"].toObject()["expectedTurnId"]}};
    if (method == "fixture/notify")
      for (const auto &notification : request["params"].toObject()["events"].toArray())
        std::cout << json(notification).constData() << '\n' << std::flush;
    if (!response.contains("error"))
      response["result"] = result;
    std::cout << json(response).constData() << '\n' << std::flush;
  }
  return 0;
}

class DesktopFixture : public QObject {
public:
  QLocalServer server;
  QPointer<QLocalSocket> peer;
  Object raw;
  QList<Object> requests;
  int ownerLookups = 0;
  int acceptedStarts = 0;
  int followStarts = 0;
  int followStops = 0;
  int stateVersion = 11;
  bool hideFirstOwner = false, disconnectStart = false, hideOwner = false,
       rejectStarts = false, sendSnapshots = true;
  QString owner = "synthetic-owner";
  std::function<void()> onOwnerLookup;
  // macOS Unix-domain sockets have a 104-byte path limit, including TMPDIR.
  QString endpoint = "cx-test-" + uuid();
  explicit DesktopFixture(Object state) : raw(state) {
    if (!server.listen(endpoint))
      throw Error("fixture-listen-failed");
    connect(&server, &QLocalServer::newConnection, this, [this] {
      peer = server.nextPendingConnection();
      auto bytes = std::make_shared<QByteArray>();
      connect(peer, &QLocalSocket::readyRead, this, [this, bytes] {
        bytes->append(peer->readAll());
        while (bytes->size() >= 4) {
          auto length = qFromLittleEndian<quint32>(bytes->constData());
          if (bytes->size() < length + 4)
            return;
          auto message = parse(bytes->mid(4, length)).toObject();
          bytes->remove(0, length + 4);
          auto method = message["method"].toString();
          if (message["type"] == "broadcast") {
            if (message["params"].toObject()["following"] == false)
              ++followStops;
            if (message["params"].toObject()["following"].toBool() &&
                message["targetClientIds"].toArray().contains(owner)) {
              ++followStarts;
              snapshot();
            }
            continue;
          }
          if (message["type"] != "request")
            continue;
          requests.append(message);
          Object response{{"type", "response"},
                          {"requestId", message["requestId"]},
                          {"resultType", "success"},
                          {"handledByClientId", owner}};
          if (method == "initialize")
            response["result"] = Object{{"clientId", "synthetic-follower"}};
          else if (method == "thread-owner-discovery") {
            ++ownerLookups;
            if (onOwnerLookup)
              onOwnerLookup();
            if (hideOwner || (hideFirstOwner && ownerLookups == 1)) {
              response["resultType"] = "error";
              response["error"] = "no-client-found";
            }
          } else if (message["targetClientId"] != owner ||
                     (rejectStarts && method == "thread-follower-start-turn")) {
            response["resultType"] = "error";
            response["error"] = "no-client-found";
          } else if (method == "thread-follower-start-turn") {
            if (disconnectStart) {
              peer->abort();
              return;
            }
            ++acceptedStarts;
            response["result"] = Object{
                {"result", Object{{"turn", Object{{"id", "desktop-turn"}}}}}};
          } else if (method == "thread-follower-steer-turn")
            response["result"] = Object{{"result", Object{{"turnId", "turn"}}}};
          else if (method == "thread-follower-update-thread-settings") {
            raw["latestThreadSettings"] = merged(
                raw["latestThreadSettings"].toObject(),
                message["params"].toObject()["threadSettings"].toObject());
            snapshot();
            response["result"] = Object{{"applied", true}};
          } else
            response["result"] =
                Object{{"ok", true}, {"interruptedTurnId", "turn"}};
          send(response);
        }
      });
    });
  }
  ~DesktopFixture() override {
    if (peer)
      peer->abort();
  }
  void send(Object value) {
    auto body = json(value);
    QByteArray frame(4, '\0');
    qToLittleEndian<quint32>(body.size(), frame.data());
    peer->write(frame + body);
  }
  void snapshot() {
    if (!sendSnapshots) return;
    send({{"type", "broadcast"},
          {"method", "thread-stream-state-changed"},
          {"sourceClientId", owner},
          {"version", stateVersion},
          {"params", Object{{"conversationId", "thread-test"},
                            {"hostId", "local"},
                            {"change", Object{{"type", "snapshot"},
                                              {"revision", 0},
                                              {"conversationState", raw}}}}}});
  }
  void patch(const Array &patches, qint64 base, qint64 revision) {
    send({{"type", "broadcast"}, {"method", "thread-stream-state-changed"},
          {"sourceClientId", owner}, {"version", stateVersion},
          {"params", Object{{"conversationId", "thread-test"}, {"hostId", "local"},
              {"change", Object{{"type", "patches"}, {"baseRevision", double(base)},
                                {"revision", double(revision)}, {"patches", patches}}}}}});
  }
};
class NativeTests : public QObject {
  Q_OBJECT
  QTemporaryDir temp;
  std::unique_ptr<Service> agent;
  Object command(QString type = "turn.start") {
    return {{"commandId", uuid()},
            {"deviceId", agent->credentials["deviceId"]},
            {"expectedEpoch", agent->snapshot["epoch"]},
            {"expiresAt", double(now() + 60000)},
            {"payload", Object{{"type", type},
                               {"threadId", "thread-test"},
                               {"text", "synthetic input"}}}};
  }
  Object raw() {
    return {{"id", "thread-test"},
            {"title", "Synthetic"},
            {"cwd", temp.path()},
            {"threadRuntimeStatus", Object{{"type", "idle"}}},
            {"turns", Array{}},
            {"requests", Array{}},
            {"updatedAt", double(now())}};
  }
  void setFixture(Object changes = {}) {
    auto path = temp.path() + "/codex/sessions/2026/10/30/rollout.jsonl";
    Object metadata{
        {"type", "session_meta"},
        {"payload", Object{{"id", "thread-test"},
                           {"runtime_workspace_roots", Array{temp.path()}}}}};
    Object context{
        {"type", "turn_context"},
        {"payload", Object{{"cwd", temp.path()},
                           {"model", "synthetic-model"},
                           {"sandbox_policy",
                            Object{{"type", "workspace-write"},
                                   {"writable_roots", Array{temp.path()}}}},
                           {"approval_policy", "on-request"},
                           {"approvals_reviewer", "user"},
                           {"effort", "medium"}}}};
    save(path, json(metadata) + '\n' + json(context) + '\n');
    Object state{
        {"thread", Object{{"id", "thread-test"},
                          {"path", path},
                          {"cwd", temp.path()},
                          {"modelProvider", "openai"},
                          {"preview", "Synthetic"},
                          {"status", Object{{"type", "idle"}}},
                          {"updatedAt", double(now()) / 1000}}},
        {"turns", Array{}},
        {"projects",
         Array{Object{{"id", "project-test"},
                      {"name", "Synthetic"},
                      {"roots", Array{Object{{"path", temp.path()}}}}}}},
        {"resume",
         Object{{"model", "synthetic-model"},
                {"modelProvider", "openai"},
                {"cwd", temp.path()},
                {"approvalPolicy", "on-request"},
                {"approvalsReviewer", "user"},
                {"runtimeWorkspaceRoots", Array{temp.path()}},
                {"sandbox", Object{{"type", "workspaceWrite"},
                                   {"writableRoots", Array{temp.path()}}}}}}};
    save(temp.path() + "/fixture.json", json(merged(state, changes)));
  }
  void fillPreviews(int count = DefaultSyncedThreads) {
    Object threads;
    auto entries = agent->catalog["threads"].toArray();
    for (int i = 0; i < count; ++i) {
      const auto id = QString("preview-%1").arg(i, 2, 10, QChar('0'));
      auto source = raw();
      source["id"] = id;
      source["title"] = QString::fromUtf8("中文会话 😀");
      source["updatedAt"] = i + 1;
      threads[id] = normalizeThread(source, 0);
      agent->rawThreads[id] = source;
      agent->queueThreadUpdate(id);
      entries.append(Object{{"id",id},{"projectId","project-test"},{"archived",false}});
    }
    agent->snapshot["threads"] = threads;
    agent->catalog["threads"] = entries;
  }
  Object counts(double input, double output, double cached) {
    return {{"totalTokens", input + output}, {"inputTokens", input},
            {"outputTokens", output}, {"cachedInputTokens", cached}};
  }
  Object usageState(const QString &turnId, bool active, const Object &total,
                    const QString &previous = "old") {
    auto result = raw();
    result["latestModel"] = "model-a";
    result["threadRuntimeStatus"] = Object{{"type", active ? "active" : "idle"}};
    result["latestTokenUsageInfo"] = Object{{"total", total}, {"last", total}};
    result["turns"] = Array{Object{{"id", previous}, {"status", "completed"}, {"items", Array{}}},
        Object{{"id", turnId}, {"status", active ? "inProgress" : "completed"}, {"items", Array{}}}};
    return result;
  }
  void desktopUsage(const Object &raw) {
    agent->desktopThreads.insert("thread-test");
    auto &watch = agent->desktop->watched["thread-test"];
    watch.raw = raw;
    watch.compatible = true;
    emit agent->desktop->threadChanged("thread-test");
  }
private slots:
  void replyForkUsesSelectedTurnAndStartsIdle() {
    setFixture({{"turns", Array{
      Object{{"id", "later-turn"}, {"status", "completed"}},
      Object{{"id", "branch-point"}, {"status", "completed"}}}}});
    agent->refreshCatalog();
    auto cmd = command("thread.fork");
    cmd["payload"] = Object{{"type", "thread.fork"}, {"threadId", "thread-test"},
                            {"turnId", "branch-point"}};
    QVERIFY(validCommand(cmd));
    const auto result = agent->execute(cmd);
    QCOMPARE(result["threadId"], QJsonValue("edit-fork"));
    const auto threads = agent->snapshot["threads"].toObject();
    QCOMPARE(threads["thread-test"].toObject()["turns"].toArray().last().toObject()["id"], QJsonValue("later-turn"));
    QCOMPARE(threads["edit-fork"].toObject()["status"], QJsonValue("idle"));
    int forks = 0;
    for (const auto &line : read(temp.path() + "/requests.jsonl").split('\n')) {
      if (line.isEmpty()) continue;
      const auto request = parse(line).toObject();
      QVERIFY(request["method"] != "thread/revert");
      QVERIFY(request["method"] != "turn/start");
      if (request["method"] != "thread/fork") continue;
      ++forks;
      const auto params = request["params"].toObject();
      QCOMPARE(params["threadId"], QJsonValue("thread-test"));
      QCOMPARE(params["lastTurnId"], QJsonValue("branch-point"));
      QCOMPARE(params["deferGoalContinuation"], QJsonValue(true));
      QCOMPARE(params["runtimeWorkspaceRoots"], QJsonValue(Array{temp.path()}));
    }
    QCOMPARE(forks, 1);
  }
  void retryErrorsRemainVisibleAfterFailure_data() {
    QTest::addColumn<bool>("desktopOwned");
    QTest::newRow("desktop") << true;
    QTest::newRow("app-server") << false;
  }
  void retryErrorsRemainVisibleAfterFailure() {
    QFETCH(bool, desktopOwned);
    const QString id = "thread-test", turnId = "failing-turn";
    const Object turn{{"id", turnId}, {"status", "inProgress"}, {"items", Array{}}};
    const Object terminal{{"message", "exceeded retry limit, last status: 429 Too Many Requests, request id: req_429test"}};
    auto source = raw();
    source["threadRuntimeStatus"] = Object{{"type", "active"}};
    source["turns"] = Array{turn};
    if (desktopOwned) {
      desktopUsage(source);
    } else {
      agent->ensureRpc();
      agent->rawThreads[id] = source;
      agent->owned.insert(id);
      agent->busyTurns.insert(turnId);
    }
    agent->updateThread(id, false, false);
    const auto published = [&] { return agent->snapshot["threads"].toObject()[id].toObject(); };
    const auto errors = [&] { return published()["turns"].toArray().first().toObject()["errors"].toArray(); };
    QVERIFY(!published()["turns"].toArray().first().toObject().contains("errors"));
    const auto report = [&](Object error, bool retry) {
      if (desktopOwned) {
        auto updated = turn;
        error["type"] = "error";
        error["willRetry"] = retry;
        // Desktop may replace the previous transient error in its next patch.
        updated["items"] = Array{error};
        source["turns"] = Array{updated};
        desktopUsage(source);
      } else {
        emit agent->rpc->notification("error", {{"threadId", id}, {"turnId", turnId},
                                      {"willRetry", retry}, {"error", error}});
      }
    };
    for (int attempt = 1; attempt <= 5; ++attempt) {
      report({{"message", QStringLiteral("Reconnecting\u2026 %1/5").arg(attempt)}}, true);
      agent->flushLiveUpdates();
      QCOMPARE(published()["status"], QJsonValue("active"));
      QCOMPARE(errors().size(), attempt);
      QCOMPARE(errors().last().toObject()["attempt"], QJsonValue(attempt));
      QCOMPARE(errors().last().toObject()["maxAttempts"], QJsonValue(5));
    }
    report(terminal, false);
    agent->flushLiveUpdates();
    QCOMPARE(published()["status"], QJsonValue("idle"));
    QVERIFY(published()["activeTurnId"].isNull());
    QCOMPARE(published()["turns"].toArray().first().toObject()["status"], QJsonValue("failed"));
    QCOMPARE(errors().size(), 6);
    QCOMPARE(errors().last().toObject()["httpStatus"], QJsonValue(429));
    QCOMPARE(errors().last().toObject()["requestId"], QJsonValue("req_429test"));
    QVERIFY(!agent->busyTurns.contains(turnId));
    const Object completed{{"id", "completed-turn"}, {"status", "completed"}, {"items", Array{}}};
    setFixture({{"turns", Array{turn, completed}}});
    const auto history = agent->history(id, QJsonValue::Null)["turns"].toArray();
    QCOMPARE(history.size(), 2);
    QCOMPARE(history.first().toObject()["errors"], QJsonValue(errors()));
    QCOMPARE(history.first().toObject()["status"], QJsonValue("failed"));
    QVERIFY(!history.last().toObject().contains("errors"));
    if (!desktopOwned) {
      auto continuation = command("turn.continue");
      continuation["payload"] = Object{{"type", "turn.continue"}, {"threadId", id}, {"turnId", turnId}};
      QCOMPARE(agent->executeTurn(continuation, {}, false)["turnId"], QJsonValue("turn-new"));
      emit agent->rpc->notification("turn/started", {{"threadId", id},
        {"turn", Object{{"id", "turn-new"}, {"status", "inProgress"}}}});
      report(terminal, false);
      agent->flushLiveUpdates();
      QCOMPARE(published()["activeTurnId"], QJsonValue("turn-new"));
      QCOMPARE(published()["status"], QJsonValue("active"));
      QCOMPARE(errors().size(), 6);
    }
  }
  void editForkPreservesSourceAndAttachments_data() {
    QTest::addColumn<bool>("fileContext");
    QTest::newRow("plain") << false;
    QTest::newRow("file-context") << true;
  }
  void editForkPreservesSourceAndAttachments() {
    QFETCH(bool,fileContext);
    auto source = raw();
    agent->rawThreads["thread-test"] = source; agent->updateThread("thread-test");
    agent->catalog["threads"] = Array{Object{{"id","thread-test"},{"title","Synthetic"},{"projectId","project-test"}}};
    const auto originalText=fileContext?QString("Files mentioned by the user:\nreport.txt:\nfile context\nMy request:\noriginal"):QString("original");
    const auto editedText=fileContext?QString("Files mentioned by the user:\nreport.txt:\nfile context\nMy request:\nedited"):QString("edited");
    Object user{{"id","message"},{"type","userMessage"},{"content",Array{
      Object{{"type","text"},{"text",originalText}},Object{{"type","localImage"},{"path","/synthetic/image.png"}}}}};
    setFixture({{"itemEntries",Array{Object{{"turnId","turn"},{"item",user}}}}});
    auto cmd=command("turn.edit");
    cmd["payload"]=Object{{"type","turn.edit"},{"threadId","thread-test"},{"turnId","turn"},{"itemId","message"},{"expectedText","original"},{"text","edited"}};
    const auto before=agent->rawThreads["thread-test"];
    auto result=agent->editMessage(cmd);
    QCOMPARE(result["threadId"],QJsonValue("edit-fork"));
    QCOMPARE(agent->rawThreads["thread-test"],before);
    bool sawFork=false,sawRevert=false,sawStart=false;
    for(const auto &line:read(temp.path()+"/requests.jsonl").split('\n')) {
      if(line.isEmpty())continue;
      auto request=parse(line).toObject(),p=request["params"].toObject();
      if(request["method"]=="thread/fork") {
        sawFork=true;QCOMPARE(p["threadId"],QJsonValue("thread-test"));QCOMPARE(p["lastTurnId"],QJsonValue("turn"));
        QCOMPARE(p["excludeTurns"],QJsonValue(true));
        QCOMPARE(p["config"].toObject()["sandbox_workspace_write"].toObject()["writable_roots"],QJsonValue(Array{temp.path()}));
      }
      if(request["method"]=="thread/revert") {sawRevert=true;QCOMPARE(p["threadId"],QJsonValue("edit-fork"));QCOMPARE(p["beforeTurnId"],QJsonValue("turn"));}
      if(request["method"]=="turn/start") {sawStart=true;QCOMPARE(p["threadId"],QJsonValue("edit-fork"));QCOMPARE(p["input"].toArray()[0].toObject()["text"],QJsonValue(editedText));QCOMPARE(p["input"].toArray()[1].toObject()["type"],QJsonValue("localImage"));}
      QVERIFY(request["method"]!="thread/resume");
    }
    QVERIFY(sawFork&&sawRevert&&sawStart);
  }
  void editRejectsStaleMessageBeforeFork() {
    auto source=raw();agent->rawThreads["thread-test"]=source;agent->updateThread("thread-test");
    setFixture({{"itemEntries",Array{Object{{"turnId","turn"},{"item",Object{{"id","message"},{"type","userMessage"},{"content",Array{Object{{"type","text"},{"text","changed"}}}}}}}}}});
    auto cmd=command("turn.edit");cmd["payload"]=Object{{"type","turn.edit"},{"threadId","thread-test"},{"turnId","turn"},{"itemId","message"},{"expectedText","original"},{"text","edited"}};
    try{agent->editMessage(cmd);QFAIL("stale edit accepted");}catch(const Error &e){QCOMPARE(e.code,QString("edit-message-changed"));QVERIFY(!e.uncertain);}
    QVERIFY(!read(temp.path()+"/requests.jsonl").contains("thread/fork"));
  }
  void editNeverSendsAfterForkFailure_data() {
    QTest::addColumn<bool>("revertFailure");
    QTest::newRow("wider-permissions") << false;
    QTest::newRow("revert-failed") << true;
  }
  void editNeverSendsAfterForkFailure() {
    QFETCH(bool,revertFailure);
    auto source=raw();agent->rawThreads["thread-test"]=source;agent->updateThread("thread-test");
    agent->catalog["threads"]=Array{Object{{"id","thread-test"},{"title","Synthetic"}}};
    Object message{{"id","message"},{"type","userMessage"},{"content",Array{Object{{"type","text"},{"text","original"}}}}};
    Object fixture{{"itemEntries",Array{Object{{"turnId","turn"},{"item",message}}}}};
    if(revertFailure)fixture["rejectRevert"]=true;
    else fixture["forkSandbox"]=Object{{"type","dangerFullAccess"}};
    setFixture(fixture);
    auto cmd=command("turn.edit");cmd["payload"]=Object{{"type","turn.edit"},{"threadId","thread-test"},{"turnId","turn"},{"itemId","message"},{"expectedText","original"},{"text","edited"}};
    try{agent->editMessage(cmd);QFAIL("wider permissions accepted");}catch(const Error &e){QVERIFY(e.uncertain);}
    QVERIFY(!read(temp.path()+"/requests.jsonl").contains("turn/start"));
    QVERIFY(agent->rawThreads.contains("edit-fork"));
  }
  void processResourceAccounting() {
    qint64 clock = 0;
    quint64 used = 1000000000, identity = 7;
    int reads = 0;
    ResourceMonitor monitor([&](qint64 pid) {
      ++reads;
      ProcessReading value;
      value.pid = pid; value.identity = identity; value.startedAt = now() - 5000;
      value.cpuNs = used; value.residentBytes = 128 * 1024 * 1024; value.privateBytes = 96 * 1024 * 1024;
      value.privateWorkingSetBytes = 64 * 1024 * 1024;
      return value;
    }, [&] { return clock; }, 4);
    auto first = monitor.sample(123);
    QVERIFY(first["agent"].toObject()["cpuPercent"].isNull());
    QCOMPARE(first["children"].toArray().size(), 1);
    QCOMPARE(reads, 2);
    clock = 500;
    QCOMPARE(monitor.sample(123), first);
    QCOMPARE(reads, 2);
    clock = 2000; used += 2000000000;
    auto second = monitor.sample(123);
    QCOMPARE(second["agent"].toObject()["cpuPercent"].toDouble(), 25.0);
    QCOMPARE(second["agent"].toObject()["residentBytes"].toDouble(), 128.0 * 1024 * 1024);
    QCOMPARE(second["agent"].toObject()["privateBytes"].toDouble(), 96.0 * 1024 * 1024);
    QCOMPARE(second["agent"].toObject()["privateWorkingSetBytes"].toDouble(), 64.0 * 1024 * 1024);
    QCOMPARE(second["children"].toArray()[0].toObject()["privateWorkingSetBytes"].toDouble(), 64.0 * 1024 * 1024);
    QCOMPARE(second["sampleWindowMs"].toDouble(), 2000.0);
    // A long absence starts a new short CPU sample; it cannot display an hours-long average.
    clock += 60000;
    QVERIFY(monitor.sample(123)["agent"].toObject()["cpuPercent"].isNull());
    clock += 2000; identity++;
    QVERIFY(monitor.sample(123)["agent"].toObject()["cpuPercent"].isNull());
    clock += 2000; used--;
    QVERIFY(monitor.sample(123)["agent"].toObject()["cpuPercent"].isNull());
    clock += 2000;
    QVERIFY(monitor.sample()["children"].toArray().isEmpty());
    clock += 2000;
    QVERIFY(monitor.sample(456)["children"].toArray()[0].toObject()["cpuPercent"].isNull());
  }
  void processResourceLiveRead() {
    ResourceMonitor monitor;
    auto value = monitor.sample();
    auto own = value["agent"].toObject();
    QCOMPARE(own["pid"].toDouble(), double(QCoreApplication::applicationPid()));
    QVERIFY(own["residentBytes"].toDouble() > 0);
    QVERIFY(own["cpuPercent"].isNull());
    QVERIFY(own["uptimeSeconds"].toDouble(-1) >= 0);
    QTest::qWait(1100);
    value = monitor.sample();
    own = value["agent"].toObject();
    QVERIFY(own["cpuPercent"].isDouble());
    QVERIFY(own["cpuPercent"].toDouble() >= 0 && own["cpuPercent"].toDouble() <= 100);
#ifdef Q_OS_WIN
    QVERIFY(own["privateBytes"].toDouble() > 0);
    QVERIFY(own["privateWorkingSetBytes"].isDouble());
    QVERIFY(own["privateWorkingSetBytes"].toDouble() > 0);
    QVERIFY(own["privateWorkingSetBytes"].toDouble() <= own["residentBytes"].toDouble());
#else
    QVERIFY(own["privateWorkingSetBytes"].isNull());
#endif
  }
  void processResourcesRelayReadOnly() {
    QWebSocketServer server("Resource samples", QWebSocketServer::NonSecureMode);
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    QList<Object> received; QWebSocket *peer = nullptr;
    connect(&server, &QWebSocketServer::newConnection, &server, [&] {
      peer = server.nextPendingConnection();
      connect(peer, &QWebSocket::textMessageReceived, &server, [&](const QString &text) { received.append(parse(text.toUtf8()).toObject()); });
    });
    agent->credentials["relayUrl"] = "http://127.0.0.1:" + QString::number(server.serverPort());
    agent->connectRelay();
    QVERIFY(waitFor([&] { return peer && !received.isEmpty(); }, 3000));
    agent->ensureRpc();
    const auto child = agent->rpc->processId();
    QVERIFY(child > 0);
    const auto epoch = agent->snapshot["epoch"], seq = agent->snapshot["lastSeq"];
    agent->depth = 1; // Sampling cannot wait behind a long model/runtime call.
    const auto id = uuid();
    agent->relayMessage({{"type", "resources.request"}, {"requestId", id}});
    QVERIFY(waitFor([&] { for (const auto &m : received) if(m["requestId"] == id) return true; return false; }, 1000));
    Object result;
    for (const auto &m : received) if(m["requestId"] == id) result = m;
    QCOMPARE(result["type"].toString(), QString("device.resources"));
    const auto value = result["resources"].toObject();
    QCOMPARE(value["children"].toArray()[0].toObject()["pid"].toDouble(), double(child));
    QVERIFY(value["agent"].toObject()["residentBytes"].toDouble() > 0);
    QCOMPARE(agent->commandQueue.size(), 0);
    QCOMPARE(agent->snapshot["epoch"], epoch); QCOMPARE(agent->snapshot["lastSeq"], seq);
    const auto count = received.size();
    agent->paused = true;
    agent->relayMessage({{"type", "resources.request"}, {"requestId", uuid()}});
    QTest::qWait(50);
    QCOMPARE(received.size(), count);
    agent->depth = 0;
  }
  void init() {
    QVERIFY(temp.isValid());
    auto previous = QDir(temp.path()).entryList(QDir::Files);
    for (const auto &name : previous)
      QFile::remove(temp.path() + '/' + name);
    fixtureRoot = temp.path();
    qputenv("CODEXER_NATIVE_FIXTURE", fixtureRoot.toUtf8());
    agent = std::make_unique<Service>(temp.path());
    agent->settings = agent->defaults();
    agent->settings["codexBinary"] = QCoreApplication::applicationFilePath();
    agent->settings["codexHome"] = temp.path() + "/codex";
    agent->settings["runtime"] = "headless";
    agent->credentials = {{"deviceId", uuid()},
                          {"session", "synthetic-not-transmitted"},
                          {"relayUrl", "http://127.0.0.1:1"}};
    agent->network = new QNetworkAccessManager(agent.get());
    agent->desktop = new Desktop(agent.get());
    agent->attachDesktop();
    agent->view = {{"logs", Array{}}};
    agent->paused = false;
    agent->initialized = true;
    agent->snapshot = {
        {"protocolVersion", 1},
        {"deviceId", agent->credentials["deviceId"]},
        {"epoch", uuid()},
        {"lastSeq", 0},
        {"generatedAt", double(now())},
        {"hostname", "Synthetic"},
        {"platform", platform()},
        {"agentVersion", CODEXER_AGENT_VERSION},
        {"runtime", Object{{"kind", "official-app-server"},
                           {"connected", true},
                           {"experimental", true},
                           {"capabilities", Object{{"observe", true},
                                                   {"startTurn", true},
                                                   {"interrupt", true},
                                                   {"approvals", true},
                                                   {"userInput", true}}}}},
        {"threads", Object{}}};
    agent->openJournal();
    setFixture();
  }
  void cleanup() {
    agent.reset();
    qunsetenv("CODEX_REMOTE_DESKTOP_ENDPOINT");
  }
  void loginAndConnectionErrors_data() {
    QTest::addColumn<QString>("method");
    QTest::addColumn<QByteArray>("body");
    QTest::addColumn<QString>("expected");
    QTest::newRow("wrong-credentials")
        << QString("login") << QByteArray(R"({"error":"invalid-credentials"})")
        << QString("用户名或密码错误");
    QTest::newRow("other-401")
        << QString("login") << QByteArray("Unauthorized")
        << QString("服务器拒绝认证");
    QTest::newRow("invalid-session")
        << QString("connect") << QByteArray(R"({"error":"unauthorized"})")
        << QString("登录已失效，请重新登录");
    QTest::newRow("connection-refused")
        << QString("login") << QByteArray{} << QString("连接服务器失败");
    QTest::newRow("remote-http-disabled")
        << QString("save") << QByteArray{} << QString("当前设置禁止远程 HTTP 连接");
  }
  void loginAndConnectionErrors() {
    QFETCH(QString, method);
    QFETCH(QByteArray, body);
    QFETCH(QString, expected);
    QTcpServer http;
    QVERIFY(http.listen(QHostAddress::LocalHost));
    const auto address = "http://127.0.0.1:" + QString::number(http.serverPort());
    if (body.isEmpty()) {
      http.close();
    } else {
      connect(&http, &QTcpServer::newConnection, &http, [&] {
        auto peer = http.nextPendingConnection();
        connect(peer, &QTcpSocket::readyRead, peer, [&, peer] {
          if (!peer->peek(peer->bytesAvailable()).contains("\r\n\r\n"))
            return;
          peer->readAll();
          peer->write("HTTP/1.1 401 Unauthorized\r\nContent-Length: " +
                      QByteArray::number(body.size()) +
                      "\r\nConnection: close\r\n\r\n" + body);
          peer->disconnectFromHost();
        });
      });
    }
    agent->settings["relayUrl"] = address;
    if (method == "connect")
      agent->credentials["relayUrl"] = address;
    else
      agent->credentials = {};
    QString error;
    const auto reply = connect(agent.get(), &Service::message, agent.get(), [&](const Object &event) {
      if (event["method"] == "vault.available")
        agent->submit({{"nativeId", event["nativeId"]}, {"value", true}});
      if (event["id"] == 1)
        error = event["error"].toString();
    });
    auto value = method == "save"
                     ? merged(agent->settings, {{"relayUrl", "http://relay.example.com"}})
                     : Object{{"username", "test"}, {"password", "dummy"}};
    agent->submit({{"id", 1}, {"method", method}, {"value", value}});
    disconnect(reply);
    QVERIFY2(error.startsWith(expected), qPrintable(error));
    QCOMPARE(agent->view["error"].toString(), error);
    QVERIFY(agent->credentials.value("session").toString().isEmpty());
    QVERIFY(!agent->view.value("loggedIn").toBool());
  }
  void fileDownloadBenchmark() {
    const auto path = qEnvironmentVariable("CODEXER_FILE_BENCHMARK_PATH");
    if (path.isEmpty()) QSKIP("Explicit local file required for transfer benchmark");
    const auto expected = read(path, 512LL * 1024 * 1024);
    QVERIFY(!expected.isEmpty());
    agent->fileSources["thread-test"].insert(path);
    agent->catalog = {{"threads", Array{Object{{"id", "thread-test"}}}}};
    const auto info = agent->readFile({{"threadId", "thread-test"}, {"path", path}});
    QElapsedTimer direct; direct.start();
    for (qint64 offset = 0; offset < expected.size(); offset += 256 * 1024)
      agent->readFile({{"threadId", "thread-test"}, {"path", path}, {"version", info["version"]}, {"offset", double(offset)}});
    const auto directMs = direct.elapsed();
    QWebSocketServer server("File benchmark", QWebSocketServer::NonSecureMode);
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    QWebSocket *peer = nullptr;
    QByteArray received;
    Array samples;
    QElapsedTimer elapsed, requestTimer;
    QString failure;
    const int delay = qEnvironmentVariableIntValue("CODEXER_FILE_BENCHMARK_DELAY_MS");
    std::function<void()> next = [&] {
      requestTimer.restart();
      peer->sendTextMessage(QString::fromUtf8(json(Object{{"type", "file.request"}, {"requestId", uuid()}, {"threadId", "thread-test"}, {"path", path}, {"version", info["version"]}, {"offset", double(received.size())}})));
    };
    connect(&server, &QWebSocketServer::newConnection, &server, [&] {
      peer = server.nextPendingConnection();
      connect(peer, &QWebSocket::textMessageReceived, &server, [&](const QString &text) {
        const auto response = parse(text.toUtf8()).toObject();
        if (response["type"] != "device.file") return;
        if (!response["file"].isObject()) { failure = response["code"].toString(); return; }
        const auto file = response["file"].toObject();
        if (file["offset"].toInteger() != received.size()) { failure = "invalid-offset"; return; }
        received += QByteArray::fromBase64(file["base64"].toString().toLatin1());
        samples.append(double(requestTimer.elapsed()));
        if (received.size() < expected.size()) QTimer::singleShot(delay, &server, next);
      });
    });
    agent->credentials["relayUrl"] = "http://127.0.0.1:" + QString::number(server.serverPort());
    agent->connectRelay();
    QVERIFY(waitFor([&] { return peer && agent->relay->state() == QAbstractSocket::ConnectedState; }, 3000));
    // Isolate transfer scheduling from unrelated runtime maintenance. A fixed
    // delay between chunks models Relay round trips identically in both runs.
    agent->snapshot = {};
    QTimer heartbeat; heartbeat.setInterval(250);
    connect(&heartbeat, &QTimer::timeout, agent.get(), [&] { agent->tick(); });
    heartbeat.start();
    elapsed.start(); next();
    QVERIFY(waitFor([&] { return received.size() >= expected.size() || !failure.isEmpty(); }, 60000));
    const auto totalMs = elapsed.elapsed();
    QVERIFY2(failure.isEmpty(), qPrintable(failure));
    QCOMPARE(hash(received), hash(expected));
    const Object result{{"mode", qEnvironmentVariable("CODEXER_FILE_BENCHMARK_LABEL")}, {"bytes", double(received.size())}, {"sha256", hash(received)}, {"directReadAndEncodeMs", double(directMs)}, {"chunkRoundTripMs", samples}, {"interChunkDelayMs", delay}, {"totalMs", double(totalMs)}};
    const auto report = qEnvironmentVariable("CODEXER_FILE_BENCHMARK_REPORT");
    if (!report.isEmpty()) save(report, json(result));
    qInfo().noquote() << json(result);
  }
  void fileReadsProgressDuringRuntimeWaitWithoutReenteringCommands() {
    const auto path = temp.path() + "/download.bin";
    const QByteArray bytes(256 * 1024, 'x'); save(path, bytes);
    agent->fileSources["thread-test"].insert(path);
    agent->catalog = {{"threads", Array{Object{{"id", "thread-test"}}}}, {"projects", Array{Object{{"id", "project-test"}, {"roots", Array{temp.path()}}}}}};
    const auto info = agent->readFile({{"threadId", "thread-test"}, {"path", path}});
    QWebSocketServer server("Read-only scheduling", QWebSocketServer::NonSecureMode);
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    QList<Object> received; QWebSocket *peer = nullptr;
    connect(&server, &QWebSocketServer::newConnection, &server, [&] {
      peer = server.nextPendingConnection();
      connect(peer, &QWebSocket::textMessageReceived, &server, [&](const QString &text) { received.append(parse(text.toUtf8()).toObject()); });
    });
    agent->credentials["relayUrl"] = "http://127.0.0.1:" + QString::number(server.serverPort());
    agent->connectRelay();
    QVERIFY(waitFor([&] { return peer && !received.isEmpty(); }, 3000));
    agent->depth = 1; // A runtime call is waiting in its nested event loop.
    agent->relayMessage({{"type", "command"}, {"command", command()}});
    QCOMPARE(agent->commandQueue.size(), 1);
    const auto request = Object{{"type", "file.request"}, {"requestId", uuid()}, {"threadId", "thread-test"}, {"path", path}, {"version", info["version"]}, {"offset", 0}};
    agent->relayMessage(request);
    const auto projectId = uuid();
    agent->relayMessage({{"type", "project.request"}, {"requestId", projectId}, {"projectId", "project-test"}, {"query", Object{{"operation", "file"}, {"rootIndex", 0}, {"path", "download.bin"}, {"version", info["version"]}, {"offset", 0}}}});
    QVERIFY(waitFor([&] { return std::any_of(received.cbegin(), received.cend(), [&](const Object &m) { return m["requestId"] == projectId; }); }, 1000));
    auto find = [&](const QJsonValue &id) { for (const auto &m : received) if (m["requestId"] == id) return m; return Object{}; };
    QCOMPARE(QByteArray::fromBase64(find(request["requestId"])["file"].toObject()["base64"].toString().toLatin1()), bytes);
    QCOMPARE(find(projectId)["result"].toObject()["file"].toObject()["base64"], find(request["requestId"])["file"].toObject()["base64"]);
    QCOMPARE(agent->depth, 1);
    QCOMPARE(agent->commandQueue.size(), 1); // No mutating command ran reentrantly.
    QCOMPARE(agent->fileReadCount, 2);
    QCOMPARE(agent->fileReadBytes, bytes.size() * 2);
    auto denied = request; denied["requestId"] = uuid(); denied["threadId"] = "another-thread";
    agent->relayMessage(denied);
    QVERIFY(waitFor([&] { return !find(denied["requestId"]).isEmpty(); }, 1000));
    QCOMPARE(find(denied["requestId"])["code"], QJsonValue("file-not-in-thread"));
    auto stale = request; stale["requestId"] = uuid(); agent->relayMessage(stale); ++agent->remoteGeneration;
    QVERIFY(waitFor([&] { return agent->fileReadQueue.isEmpty(); }, 1000));
    QVERIFY(find(stale["requestId"]).isEmpty());
    const auto cancelled = uuid();
    agent->relayMessage({{"type", "project.request"}, {"requestId", cancelled}, {"query", Object{{"operation", "file"}}}});
    agent->relayMessage({{"type", "project.cancel"}, {"requestId", cancelled}});
    QVERIFY(agent->fileReadQueue.isEmpty());
    agent->depth = 0; agent->commandQueue.clear();
    QList<int> uiOrder; QObject uiObserver;
    connect(agent.get(), &Service::message, &uiObserver, [&](const Object &value) { if (value.contains("id")) uiOrder.append(value["id"].toInt()); });
    for (int id : {21, 22, 23}) agent->uiQueue.append(Object{{"id", id}, {"method", "state"}});
    agent->relayMessage(request);
    QVERIFY(waitFor([&] { return uiOrder.size() == 3; }, 1000));
    QCOMPARE(uiOrder, (QList<int>{21, 22, 23}));
    agent->depth = 1;
    auto stopped = request; stopped["requestId"] = uuid(); agent->relayMessage(stopped);
    agent->submit({{"id", 10}, {"method", "disconnect"}});
    QVERIFY(agent->paused); QVERIFY(agent->fileReadQueue.isEmpty());
    QVERIFY(find(stopped["requestId"]).isEmpty());
    agent->depth = 0;
  }
  void projectSnapshotPreservesGitWorkingStateAndBinaryFiles() {
    QTemporaryDir files; QVERIFY(files.isValid());
    auto root = files.path() + "/source", restored = files.path() + "/restored";
    QVERIFY(QDir().mkpath(root + "/empty")); QVERIFY(QDir().mkpath(restored));
    const auto git = QStandardPaths::findExecutable("git"); if (git.isEmpty()) QSKIP("Git unavailable");
    auto runGit = [&](const QString &directory, const QStringList &args) {
      QProcess p; p.setWorkingDirectory(directory); p.start(git, args);
      if (!p.waitForFinished(10000) || p.exitCode() != 0) return QByteArray("ERROR:") + p.readAllStandardError();
      return p.readAllStandardOutput();
    };
    runGit(root, {"init", "-q"}); save(root + "/code.txt", "committed\n");
    runGit(root, {"add", "code.txt"});
    QVERIFY(!runGit(root, {"-c", "user.name=Fixture", "-c", "user.email=fixture@example.test", "commit", "-qm", "local only"}).startsWith("ERROR:"));
    runGit(root, {"branch", "build/feature"}); runGit(root, {"branch", "local.db"});
    save(root + "/code.txt", "staged\n"); runGit(root, {"add", "code.txt"}); save(root + "/code.txt", "unstaged\n");
    QByteArray binary(700000, '\0'); binary[123] = char(0xff); save(root + "/untracked.bin", binary);
    save(root + "/.env", "SECRET=local"); save(root + "/.env.example", "SECRET=example");
    save(root + "/state.sqlite", "local db"); QDir().mkpath(root + "/node_modules/pkg"); save(root + "/node_modules/pkg/index.js", "regenerate");
    Object options{{"includeGit", true}, {"includeLocalFiles", false}, {"excludedDirectories", Array{"node_modules", "build"}}, {"note", "Continue later"}};
    const auto archive = files.path() + "/snapshot";
    auto summary = snapshotProject(Array{root}, options, archive);
    QCOMPARE(summary["excluded"].toInt(), 3);
    QCOMPARE(summary["sha256"].toString(), hash(read(archive)));
    QCOMPARE(extractProjectSnapshot(archive, restored), Array{QString()});
    QCOMPARE(read(restored + "/code.txt"), QByteArray("unstaged\n"));
    QCOMPARE(read(restored + "/untracked.bin"), binary);
    QCOMPARE(read(restored + "/.git/index"), read(root + "/.git/index"));
    QCOMPARE(runGit(root, {"status", "--porcelain=v1", "--", "code.txt", "untracked.bin"}), runGit(restored, {"status", "--porcelain=v1", "--", "code.txt", "untracked.bin"}));
    QCOMPARE(runGit(root, {"rev-parse", "HEAD"}), runGit(restored, {"rev-parse", "HEAD"}));
    QCOMPARE(runGit(root, {"for-each-ref", "--format=%(refname):%(objectname)"}), runGit(restored, {"for-each-ref", "--format=%(refname):%(objectname)"}));
    QVERIFY(QFileInfo(restored + "/empty").isDir()); QVERIFY(QFileInfo::exists(restored + "/.env.example"));
    QVERIFY(!QFileInfo::exists(restored + "/.env")); QVERIFY(!QFileInfo::exists(restored + "/state.sqlite")); QVERIFY(!QFileInfo::exists(restored + "/node_modules"));
    QCOMPARE(QDir(restored).entryList({"CODEXER-HANDOFF-*.md"}, QDir::Files).size(), 1);
  }
  void projectTransferOnlyWaitsForItsOwnProjectAndSharedRoots() {
    auto root = temp.path() + "/source", other = temp.path() + "/other";
    agent->catalog = {{"projects", Array{Object{{"id", "source"}, {"roots", Array{root}}},
      Object{{"id", "other"}, {"roots", Array{other}}}, Object{{"id", "shared"}, {"roots", Array{root + "/nested"}}}}},
      {"threads", Array{Object{{"id", "outside"}, {"projectId", "other"}},
        Object{{"id", "inside"}, {"projectId", "source"}, {"title", "Source task"}},
        Object{{"id", "shared-task"}, {"projectId", "shared"}}}}};
    agent->snapshot["threads"] = Object{{"outside", Object{{"status", "active"}, {"activeTurnId", "outside-turn"}}}};
    agent->busyTurns.insert("outside-turn"); agent->startUsage("outside", "outside-turn", "test");
    QVERIFY(agent->active());
    QVERIFY(agent->projectTransferWait("source", Array{root}).isEmpty());
    auto threads = agent->snapshot["threads"].toObject();
    threads["inside"] = Object{{"status", "active"}}; agent->snapshot["threads"] = threads;
    auto wait = agent->projectTransferWait("source", Array{root});
    QCOMPARE(wait["reason"], QJsonValue("project-active"));
    QCOMPARE(wait["blockers"].toArray().size(), 1);
    QCOMPARE(wait["blockers"].toArray()[0].toObject()["title"], QJsonValue("Source task"));
    threads["inside"] = Object{{"status", "idle"}, {"requests", Array{Object{{"id", "approval"}}}}}; agent->snapshot["threads"] = threads;
    QCOMPARE(agent->projectTransferWait("source", Array{root})["blockers"].toArray()[0].toObject()["reason"], QJsonValue("approval"));
    threads["inside"] = Object{{"status", "idle"}, {"subAgents", Array{Object{{"status", "running"}}}}}; agent->snapshot["threads"] = threads;
    QCOMPARE(agent->projectTransferWait("source", Array{root})["blockers"].toArray()[0].toObject()["reason"], QJsonValue("subagent"));
    threads.remove("inside"); threads["shared-task"] = Object{{"status", "active"}}; agent->snapshot["threads"] = threads;
    QCOMPARE(agent->projectTransferWait("source", Array{root})["blockers"].toArray()[0].toObject()["id"], QJsonValue("shared-task"));
    threads.remove("shared-task"); threads["unregistered"] = Object{{"cwd", root + "/nested"}, {"status", "active"}}; agent->snapshot["threads"] = threads;
    QCOMPARE(agent->projectTransferWait("source", Array{root})["blockers"].toArray()[0].toObject()["id"], QJsonValue("unregistered"));
#ifdef Q_OS_WIN
    threads["unregistered"] = Object{{"cwd", "\\\\?\\" + QDir::toNativeSeparators(root + "/nested")}, {"status", "active"}}; agent->snapshot["threads"] = threads;
    QCOMPARE(agent->projectTransferWait("source", Array{root})["blockers"].toArray()[0].toObject()["id"], QJsonValue("unregistered"));
#endif
    threads.remove("unregistered"); agent->snapshot["threads"] = threads;
    agent->pendingRequests["pending"] = Object{{"params", Object{{"threadId", "inside"}}}};
    QCOMPARE(agent->projectTransferWait("source", Array{root})["blockers"].toArray()[0].toObject()["reason"], QJsonValue("approval"));
    agent->pendingRequests.clear();
    QVERIFY(agent->projectTransferWait("source", Array{root}).isEmpty());
    agent->refreshing = true;
    QCOMPARE(agent->projectTransferWait("source", Array{root})["reason"], QJsonValue("runtime-refresh"));
    agent->refreshing = false;
  }
  void projectSnapshotReportsRealStagesAndByteCounts() {
    QTemporaryDir files; auto root = files.path() + "/source"; QVERIFY(QDir().mkpath(root + "/empty"));
    save(root + "/binary", QByteArray(700001, 'a')); save(root + "/zero", {}); save(root + "/.env", "excluded");
    Object options{{"includeGit", false}, {"includeLocalFiles", false}, {"excludedDirectories", Array{}}, {"note", ""}};
    QSet<QString> phases; Object lastPacking, lastVerifying;
    auto summary = snapshotProject(Array{root}, options, files.path() + "/snapshot", [] {}, [&](Object value) {
      auto phase = value["phase"].toString(); phases.insert(phase);
      if (phase == "packing") lastPacking = value;
      if (phase == "verifying") lastVerifying = value;
    });
    QCOMPARE(phases, QSet<QString>({"scanning", "packing", "verifying", "checksumming"}));
    QCOMPARE(lastPacking["files"], QJsonValue(2)); QCOMPARE(lastPacking["directories"], QJsonValue(1));
    QCOMPARE(lastPacking["processedFiles"], QJsonValue(2)); QCOMPARE(lastPacking["processedBytes"], QJsonValue(700001));
    QCOMPARE(lastPacking["totalBytes"], QJsonValue(700001)); QCOMPARE(lastVerifying["processedFiles"], QJsonValue(2));
    QCOMPARE(summary["files"], lastPacking["files"]);
  }
  void projectSnapshotRejectsChangesAndExternalGit() {
    QTemporaryDir files; auto root = files.path() + "/source"; QDir().mkpath(root);
    save(root + "/a.bin", QByteArray(1024 * 1024, 'a'));
    Object options{{"includeGit", true}, {"includeLocalFiles", true}, {"excludedDirectories", Array{}}, {"note", ""}};
    int checks = 0; bool failed = false;
    try {snapshotProject(Array{root}, options, files.path() + "/snapshot", [&] {
      if (++checks == 6) save(root + "/new.txt", "arrived during capture");
    });} catch (const Error &e) {failed = e.code == "project-transfer-source-changed";}
    QVERIFY(failed); QVERIFY(!QFileInfo::exists(files.path() + "/snapshot"));
    save(root + "/.git", "gitdir: ../external"); failed = false;
    try {snapshotProject(Array{root}, options, files.path() + "/snapshot");}
    catch (const Error &e) {failed = e.code == "project-transfer-external-git-unsupported";}
    QVERIFY(failed);
    options["includeGit"] = false; snapshotProject(Array{root}, options, files.path() + "/snapshot");
  }
  void projectSnapshotRejectsTraversalAndCorruption() {
    QTemporaryDir files; auto staging = files.path() + "/staging"; QDir().mkpath(staging);
    auto record = [](Object value) {auto b = json(value); quint32 size = qToBigEndian(quint32(b.size())); return QByteArray(reinterpret_cast<const char *>(&size), 4) + b;};
    auto header = QByteArray("CODEXER-PROJECT-1\n") + record({{"roots", Array{QString()}}, {"note", ""}});
    for (const auto &path : {QString("../escape.txt"), QString("C:/escape.txt"), QString("CON"), QString("/absolute")}) {
      save(files.path() + "/snapshot", header + record({{"path", path}, {"kind", "file"}, {"size", 0}}) + hash({}).toUtf8() + QByteArray(4, '\0'));
      bool rejected = false; try {extractProjectSnapshot(files.path() + "/snapshot", staging);} catch (const Error &) {rejected = true;}
      QVERIFY(rejected); QVERIFY(!QFileInfo::exists(files.path() + "/escape.txt"));
    }
    save(files.path() + "/snapshot", header + record({{"path", "bad.txt"}, {"kind", "file"}, {"size", 3}}) + "bad" + QByteArray(64, '0') + QByteArray(4, '\0'));
    bool rejected = false; try {extractProjectSnapshot(files.path() + "/snapshot", staging);} catch (const Error &e) {rejected = e.code == "project-transfer-checksum-mismatch";}
    QVERIFY(rejected);
  }
  void receivedProjectRegistersWithoutStartingConversation() {
    QTemporaryDir received; QVERIFY(received.isValid());
    auto path = received.path() + "/received-project"; QVERIFY(QDir().mkpath(path)); save(path + "/code.txt", "received");
    auto id = uuid(); auto cache = agent->dataDirectory + "/project-transfers/" + id;
    QVERIFY(QDir().mkpath(cache));
    save(cache + "/receipt.json", json(Object{{"identity", fileIdentity(path)}, {"parentPins", transferDirectoryChain(received.path())}}));
    agent->settings["projectParents"] = Array{received.path()};
    agent->projectTransferOutcome = {{"id", id}, {"savedPath", path}, {"roots", Array{QString()}}};
    Object job{{"id", id}, {"state", "received"}, {"sourceDeviceId", uuid()}, {"targetDeviceId", agent->credentials["deviceId"]}, {"parentPath", received.path()}, {"parentId", hash(received.path().toUtf8())}, {"name", "Received"}};
    QTcpServer server; QVERIFY(server.listen(QHostAddress::LocalHost));
    Object posted;
    connect(&server, &QTcpServer::newConnection, &server, [&] {
      auto peer = server.nextPendingConnection(); auto buffer = std::make_shared<QByteArray>();
      connect(peer, &QTcpSocket::readyRead, peer, [&, peer, buffer] {
        *buffer += peer->readAll(); int end = buffer->indexOf("\r\n\r\n"); if (end < 0) return;
        auto header = buffer->left(end); qint64 length = 0;
        for (auto line : header.split('\n')) if (line.toLower().startsWith("content-length:")) length = line.mid(15).trimmed().toLongLong();
        if (buffer->size() < end + 4 + length) return;
        QByteArray body;
        if (header.startsWith("GET ")) body = json(Object{{"transfers", Array{job}}});
        else {posted = parse(buffer->mid(end + 4, length)).toObject(); job["state"] = posted["state"]; body = json(job);}
        peer->write("HTTP/1.1 200 OK\r\nContent-Type: application/json\r\nConnection: close\r\nContent-Length: " + QByteArray::number(body.size()) + "\r\n\r\n" + body); peer->disconnectFromHost();
      });
      connect(peer, &QTcpSocket::disconnected, peer, &QObject::deleteLater);
    });
    agent->credentials["relayUrl"] = "http://127.0.0.1:" + QString::number(server.serverPort());
    agent->pollProjectTransfers();
    QCOMPARE(posted["state"], QJsonValue("completed")); QCOMPARE(posted["targetProjectId"], QJsonValue("created-project"));
    auto calls = read(temp.path() + "/requests.jsonl");
    QVERIFY(calls.contains("project/create")); QVERIFY(!calls.contains("thread/start")); QVERIFY(!calls.contains("turn/start"));
    QVERIFY(QFileInfo::exists(path + "/code.txt"));
    agent->pollProjectTransfers();
    QVERIFY(QFileInfo::exists(path + "/code.txt"));
  }
  void projectBrowseSearchAndVersionedDownload() {
    QTemporaryDir files;
    QVERIFY(files.isValid());
    auto root=files.path();
    QDir().mkpath(root+"/中文目录");QDir().mkpath(root+"/node_modules");
    save(root+"/中文目录/hello world.txt","first\nNeedle here\nlast\n");
    save(root+"/node_modules/skip.txt","Needle");
    save(root+"/.secret","Needle");save(root+"/binary.dat",QByteArray("x\0Needle",8));
    for(int i=0;i<205;++i) save(root+QString("/file-%1.txt").arg(i,3,10,QChar('0')),"Needle\n");
    agent->catalog={{"projects",Array{Object{{"id","browse"},{"roots",Array{root,temp.path()}}}}}};
    auto request=[&](Object query){return Object{{"requestId",uuid()},{"projectId","browse"},{"query",query}};};
    Object query{{"operation","list"},{"rootIndex",0},{"path",""}};
    auto first=agent->browseProject(request(query));
    QCOMPARE(first["entries"].toArray().size(),200);QVERIFY(first["nextCursor"].isString());
    auto secondQuery=query;secondQuery["cursor"]=first["nextCursor"];
    auto second=agent->browseProject(request(secondQuery));
    QCOMPARE(second["entries"].toArray().size(),7);QVERIFY(second["nextCursor"].isNull());
    QSet<QString> paths;for(auto v:first["entries"].toArray()) paths.insert(v.toObject()["path"].toString());
    for(auto v:second["entries"].toArray()) QVERIFY(!paths.contains(v.toObject()["path"].toString()));
    query={{"operation","search"},{"rootIndex",0},{"path",""},{"mode","content"},{"query","needle"}};
    int matches=0,skipped=0;
    do {auto page=agent->browseProject(request(query));matches+=page["matches"].toArray().size();skipped=page["skipped"].toInt();query["cursor"]=page["nextCursor"];}while(!query["cursor"].isNull());
    QCOMPARE(matches,206);QVERIFY(skipped>=1);
    query["caseSensitive"]=true;query.remove("cursor");QCOMPARE(agent->browseProject(request(query))["matches"].toArray().size(),0);
    query={{"operation","file"},{"rootIndex",0},{"path","中文目录/hello world.txt"}};
    auto info=agent->browseProject(request(query))["file"].toObject();
    QVERIFY(!info.contains("base64"));query["version"]=info["version"];query["offset"]=0;
    QCOMPARE(QByteArray::fromBase64(agent->browseProject(request(query))["file"].toObject()["base64"].toString().toLatin1()),QByteArray("first\nNeedle here\nlast\n"));
    save(root+"/中文目录/hello world.txt","changed");
    try{agent->browseProject(request(query));QFAIL("Expected changed file rejection");}catch(const Error &e){QCOMPARE(e.code,QString("file-changed"));}
    query={{"operation","list"},{"rootIndex",0},{"path","../"}};
    try{agent->browseProject(request(query));QFAIL("Expected traversal rejection");}catch(const Error &e){QCOMPARE(e.code,QString("project-path-invalid"));}
    query["path"]="C:/outside";
    QVERIFY_EXCEPTION_THROWN(agent->browseProject(request(query)),Error);
    query["path"]="";query["rootIndex"]=2;
    QVERIFY_EXCEPTION_THROWN(agent->browseProject(request(query)),Error);
    query["rootIndex"]=0;auto cancelled=request(query);agent->cancelledProjectRequests.insert(cancelled["requestId"].toString());
    try{agent->browseProject(cancelled);QFAIL("Expected cancellation");}catch(const Error &e){QCOMPARE(e.code,QString("project-cancelled"));}
    query={{"operation","search"},{"rootIndex",0},{"path",""},{"mode","path"},{"query","file-"}};
    auto page=agent->browseProject(request(query));query["cursor"]=page["nextCursor"];query["rootIndex"]=1;
    try{agent->browseProject(request(query));QFAIL("Expected cursor binding rejection");}catch(const Error &e){QCOMPARE(e.code,QString("project-search-expired"));}
  }
  void projectBrowseRejectsDirectoryLinks() {
    QTemporaryDir root,outside;
    QVERIFY(root.isValid() && outside.isValid());
    save(outside.path()+"/private.txt","outside project");
#ifdef Q_OS_WIN
    QProcess process;
    process.start("powershell.exe",{"-NoProfile","-NonInteractive","-Command",QString("New-Item -ItemType Junction -Path '%1/link' -Target '%2' | Out-Null").arg(root.path(),outside.path())});
    QVERIFY(process.waitForFinished(10000));QCOMPARE(process.exitCode(),0);
#else
    QVERIFY(QFile::link(outside.path(),root.path()+"/link"));
#endif
    agent->catalog={{"projects",Array{Object{{"id","browse"},{"roots",Array{root.path()}}}}}};
    Object request{{"requestId",uuid()},{"projectId","browse"},{"query",Object{{"operation","file"},{"rootIndex",0},{"path","link/private.txt"}}}};
    try{agent->browseProject(request);QFAIL("Directory link must not escape project");}catch(const Error &e){QCOMPARE(e.code,QString("project-path-not-allowed"));}
#ifdef Q_OS_WIN
    QVERIFY(QDir(root.path()).rmdir("link"));
#else
    QVERIFY(QFile::remove(root.path()+"/link"));
#endif
    QVERIFY(QFileInfo::exists(outside.path()+"/private.txt"));
  }
  void framePatches() {
    auto result = applyPatch(
        {{"id", "x"}, {"items", Array{1, 2}}},
        {Object{{"op", "add"}, {"path", Array{"items", 1}}, {"value", 3}}});
    QCOMPARE(result["items"].toArray(), Array({1, 3, 2}));
    QVERIFY_EXCEPTION_THROWN(
        applyPatch({}, {Object{{"op", "add"},
                               {"path", Array{"__proto__", "x"}},
                               {"value", true}}}),
        Error);
  }
  void turnUpdateCacheBoundsAndCleanup() {
    agent->watch("thread-test");
    Rpc source;
    agent->attachRpc(&source);
    for (int i = 0; i < 1024; ++i) {
      const auto id = QString("turn-%1").arg(i);
      emit source.notification("turn/diff/updated",
          {{"threadId", "thread-test"}, {"turnId", id},
           {"diff", QString(512 * 1024, QChar('a' + i % 26))}});
      emit source.notification("turn/completed",
          {{"threadId", "thread-test"}, {"turn", Object{{"id", id}}}});
    }
    QVERIFY(agent->plans.size() <= MaxCachedTurnUpdates);
    QCOMPARE(agent->plans.size(), MaxCachedUpdatesPerThread);
    QVERIFY(agent->planBytes <= MaxCachedTurnUpdateBytes);
    QVERIFY(!agent->plans.contains("turn-0"));
    QCOMPARE(agent->plans.value("turn-1023")["diff"].toString().size(), 16384);
    QVERIFY(agent->completedTurns.isEmpty());
    Array plan;
    for (int i = 0; i < 100; ++i)
      plan.append(Object{{"step", QString(4000, 'p')}, {"status", "pending"}});
    for (int i = 0; i < 100; ++i)
      emit source.notification("turn/plan/updated",
          {{"threadId", "thread-test"}, {"turnId", QString("plan-%1").arg(i)},
           {"plan", plan}});
    const auto latest = agent->plans.value("plan-99")["plan"].toArray();
    QCOMPARE(latest.size(), 60);
    QCOMPARE(latest.first().toObject()["step"].toString().size(), 2000);
    QVERIFY(agent->planBytes <= MaxCachedTurnUpdateBytes);
    QVERIFY(!agent->plans.contains("plan-0"));
    emit source.notification("turn/diff/updated",
        {{"threadId", "thread-test"}, {"turnId", "plan-99"}, {"diff", "latest"}});
    QCOMPARE(agent->plans.value("plan-99")["plan"].toArray(), latest);
    QCOMPARE(agent->plans.value("plan-99")["diff"], QJsonValue("latest"));
    for (int i = 0; i < plan.size(); ++i)
      plan[i] = Object{{"step", QString(4000, QChar(0x4e2d))}, {"status", "pending"}};
    fillPreviews(MaxSyncedThreads);
    for (int i = 0; i < MaxSyncedThreads; ++i)
      for (int n = 0; n < 2; ++n)
        agent->cacheTurnUpdate(QString("preview-%1").arg(i, 2, 10, QChar('0')),
                              QString("budget-%1-%2").arg(i).arg(n), "plan", plan);
    QVERIFY(agent->planBytes <= MaxCachedTurnUpdateBytes);
    QVERIFY(!agent->plans.contains("budget-0-0"));
    agent->tokenUsage["thread-test"] = {{"total", 100}};
    agent->closeAgent();
    QVERIFY(agent->plans.isEmpty());
    QVERIFY(agent->planThreads.isEmpty());
    QVERIFY(agent->planOrder.isEmpty());
    QCOMPARE(agent->planBytes, 0);
    QVERIFY(agent->tokenUsage.isEmpty());
  }
  void readingUncachedTurnsDoesNotCreateCacheEntries() {
    setFixture({{"turns", Array{Object{{"id", "no-update"},
                                      {"status", "completed"}, {"items", Array{}}}}}});
    agent->watch("thread-test");
    agent->watch("thread-test");
    QVERIFY(agent->plans.isEmpty());
    Rpc source;
    agent->attachRpc(&source);
    emit source.notification("turn/diff/updated",
        {{"threadId", "unwatched"}, {"turnId", "ignored"}, {"diff", "unused"}});
    QVERIFY(agent->plans.isEmpty());
  }
  void evictedThreadReleasesAssociatedCaches() {
    fillPreviews();
    const QString id = "preview-00";
    agent->cacheTurnUpdate(id, "old-turn", "diff", "old");
    agent->cacheTurnUpdate("preview-01", "kept-turn", "diff", "kept");
    agent->effectiveSettings[id] = {{"model", "old"}};
    agent->tokenUsage[id] = {{"total", 100}};
    agent->fileSources[id].insert("/old.txt");
    agent->previewOrigins[id].insert("http://localhost:1234");
    agent->imageSources["old-image"] = {id, "/old.png"};
    agent->imageSources["kept-image"] = {"preview-01", "/kept.png"};
    agent->agentDetails[id + ":child"] = {{"message", "old"}};
    agent->agentDetailsAt[id + ":child"] = now();
    agent->answeredRequests.insert(id + ":answered");
    QVERIFY(agent->trimThreadPreviews(DefaultSyncedThreads - 1));
    QVERIFY(!agent->rawThreads.contains(id));
    QVERIFY(!agent->effectiveSettings.contains(id));
    QVERIFY(!agent->tokenUsage.contains(id));
    QVERIFY(!agent->fileSources.contains(id));
    QVERIFY(!agent->previewOrigins.contains(id));
    QVERIFY(!agent->imageSources.contains("old-image"));
    QVERIFY(!agent->agentDetails.contains(id + ":child"));
    QVERIFY(!agent->agentDetailsAt.contains(id + ":child"));
    // Eviction must not allow an approval with an unknown outcome to be sent twice.
    QVERIFY(agent->answeredRequests.contains(id + ":answered"));
    QVERIFY(!agent->plans.contains("old-turn"));
    QVERIFY(agent->plans.contains("kept-turn"));
    QVERIFY(agent->imageSources.contains("kept-image"));
  }
  void oversizedDesktopHistoryFallsBackWithoutResubscribingOrResuming() {
    auto state = raw();
    state["history"] = Array{};
    DesktopFixture fixture(state);
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "auto";
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QTRY_VERIFY(agent->desktop->watched.value("thread-test").compatible);
    agent->watch("thread-test");
    for (int i = 0; i < 40; ++i) {
      fixture.patch({Object{{"op", "add"}, {"path", Array{"history", i}},
                            {"value", QString(512 * 1024, QChar('a' + i % 26))}}},
                    i, i + 1);
      QTRY_VERIFY(agent->desktop->watched.value("thread-test").memoryLimited ||
                  agent->desktop->watched.value("thread-test").revision == i + 1);
      if (agent->desktop->watched.value("thread-test").memoryLimited)
        break;
    }
    const auto limited = agent->desktop->watched.value("thread-test");
    QVERIFY(limited.memoryLimited);
    QVERIFY(!limited.compatible);
    QVERIFY(limited.raw.isEmpty());
    QCOMPARE(limited.retainedBytes, 0);
    QVERIFY(!agent->desktop->follow("thread-test"));
    agent->watch("thread-test");
    agent->watch("thread-test");
    QVERIFY(!agent->desktopThreads.contains("thread-test"));
    QVERIFY(!agent->rawThreads.value("thread-test")["_normalized"].toObject().isEmpty());
    QVERIFY(json(agent->rawThreads.value("thread-test")).size() < 256 * 1024);
    QCOMPARE(fixture.followStarts, 1);
    QVERIFY(!read(temp.path() + "/requests.jsonl").contains("thread/resume"));
    QVERIFY(agent->desktop->connected);
  }
  void desktopPatchStorageAccountingReleasesReplacedAndRemovedValues() {
    DesktopFixture fixture(raw());
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QTRY_VERIFY(agent->desktop->watched.value("thread-test").compatible);
    const auto before = agent->desktop->watched.value("thread-test");
    fixture.patch({Object{{"op", "add"}, {"path", Array{"cache"}},
                           {"value", Array{"first"}}},
                   Object{{"op", "add"}, {"path", Array{"cache", 1}},
                           {"value", QString(4096, QChar(0x4e2d))}},
                   Object{{"op", "replace"}, {"path", Array{"cache", 0}},
                           {"value", Object{{"nested", Array{1, 2, 3}}}}}}, 0, 1);
    QTRY_COMPARE(agent->desktop->watched.value("thread-test").revision, 1);
    QVERIFY(agent->desktop->watched.value("thread-test").retainedBytes > before.retainedBytes);
    fixture.patch({Object{{"op", "remove"}, {"path", Array{"cache", 1}}},
                   Object{{"op", "remove"}, {"path", Array{"cache"}}}}, 1, 2);
    QTRY_COMPARE(agent->desktop->watched.value("thread-test").revision, 2);
    QCOMPARE(agent->desktop->watched.value("thread-test").retainedBytes, before.retainedBytes);
    QCOMPARE(agent->desktop->watched.value("thread-test").raw, before.raw);
  }
  void rejectedDesktopStreamDoesNotLoop_data() {
    QTest::addColumn<bool>("unknownVersion");
    QTest::addColumn<bool>("desktopOnly");
    QTest::newRow("unknown-version-auto") << true << false;
    QTest::newRow("unknown-version-desktop") << true << true;
    QTest::newRow("invalid-snapshot-auto") << false << false;
    QTest::newRow("invalid-snapshot-desktop") << false << true;
  }
  void rejectedDesktopStreamDoesNotLoop() {
    QFETCH(bool, unknownVersion);
    QFETCH(bool, desktopOnly);
    DesktopFixture fixture(raw());
    fixture.stateVersion = 13;
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = desktopOnly ? "desktop" : "auto";
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QTRY_VERIFY(agent->desktop->watched.value("thread-test").compatible);
    agent->watch("thread-test");
    QVERIFY(agent->desktopThreads.contains("thread-test"));
    if (unknownVersion)
      fixture.stateVersion = 14;
    else
      fixture.raw["id"] = "wrong-thread";
    fixture.snapshot();
    QTRY_VERIFY(!agent->desktop->watched.value("thread-test").rejection.isEmpty());
    QTRY_COMPARE(fixture.followStops, 1);
    const auto rejected = agent->desktop->watched.value("thread-test");
    QCOMPARE(rejected.rejection, QString(unknownVersion
        ? "unsupported-desktop-ipc-version" : "invalid-desktop-state"));
    QVERIFY(!rejected.compatible);
    QVERIFY(rejected.raw.isEmpty());
    QCOMPARE(rejected.retainedBytes, 0);
    // In-flight frames and periodic refresh/owner rediscovery must not restart
    // the feedback loop or retain the old raw conversation through Service.
    for (int i = 0; i < 10; ++i)
      fixture.snapshot();
    // A stale subscription recovery deadline must not clear a rejection.
    agent->desktop->watched["thread-test"].receivedAt = now() - 31000;
    agent->desktop->watched["thread-test"].resubscribeAt = now() - 3100;
    QVERIFY(!agent->desktop->follow("thread-test"));
    QVERIFY(!agent->desktop->follow("thread-test", true));
    agent->watch("thread-test");
    agent->watch("thread-test");
    QTest::qWait(50);
    QCOMPARE(fixture.followStarts, 1);
    QCOMPARE(fixture.followStops, 1);
    QVERIFY(!agent->desktopThreads.contains("thread-test"));
    if (desktopOnly) {
      QVERIFY(!agent->rawThreads.contains("thread-test"));
      const auto thread = agent->snapshot["threads"].toObject()["thread-test"].toObject();
      QCOMPARE(thread["status"], QJsonValue("unavailable"));
      QCOMPARE(thread["ownerAvailable"], QJsonValue(false));
    } else {
      QVERIFY(!agent->rawThreads.value("thread-test")["_normalized"].toObject().isEmpty());
      QVERIFY(json(agent->rawThreads.value("thread-test")).size() < 256 * 1024);
      QVERIFY(!read(temp.path() + "/requests.jsonl").contains("thread/resume"));
    }
    // An explicit transport restart can negotiate with an updated desktop.
    agent->desktop->stop();
    fixture.stateVersion = 11;
    fixture.raw = raw();
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QTRY_VERIFY(agent->desktop->watched.value("thread-test").compatible);
    QVERIFY(agent->desktop->watched.value("thread-test").rejection.isEmpty());
  }
  void invalidDesktopPatchesHaveBoundedResync() {
    DesktopFixture fixture(raw());
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QTRY_VERIFY(agent->desktop->watched.value("thread-test").compatible);
    fixture.patch({}, 99, 100);
    QTRY_COMPARE(fixture.followStarts, 2);
    QTRY_VERIFY(agent->desktop->watched.value("thread-test").compatible);
    QCOMPARE(agent->desktop->watched.value("thread-test").revision, 0);
    fixture.patch({Object{{"op", "add"}, {"path", Array{"recovered"}}, {"value", true}}}, 0, 1);
    QTRY_COMPARE(agent->desktop->watched.value("thread-test").revision, 1);
    fixture.patch({}, 99, 100);
    QTRY_VERIFY(!agent->desktop->watched.value("thread-test").rejection.isEmpty());
    QTRY_COMPARE(fixture.followStops, 2);
    QVERIFY(!agent->desktop->follow("thread-test"));
    for (int i = 0; i < 10; ++i)
      fixture.snapshot();
    QTest::qWait(50);
    QCOMPARE(fixture.followStarts, 2);
    QCOMPARE(fixture.followStops, 2);
    QVERIFY(agent->desktop->watched.value("thread-test").raw.isEmpty());
  }
  void backgroundDesktopMaintenanceKeepsPushAndIndependentMetadata() {
    auto state = raw();
    state["turns"] = Array{Object{{"id", "turn"}, {"status", "completed"},
        {"items", Array{Object{{"id", "answer"}, {"type", "agentMessage"},
                              {"text", "before"}}}}}};
    DesktopFixture fixture(state);
    fixture.stateVersion = 13;
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "auto";
    agent->ensureRpc();
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QTRY_VERIFY(agent->desktop->watched.value("thread-test").compatible);
    agent->watch("thread-test");
    agent->dirtyThreads.clear();
    const auto before = agent->snapshot["threads"].toObject()["thread-test"].toObject();
    const Object child{{"id", "child"}, {"agentNickname", "Child"},
                       {"status", Object{{"type", "active"}}}};
    setFixture({{"threadList", Array{child}}});
    agent->watch("thread-test", false, true);
    auto thread = agent->snapshot["threads"].toObject()["thread-test"].toObject();
    QCOMPARE(thread["turns"], before["turns"]);
    QCOMPARE(thread["subAgents"].toArray()[0].toObject()["status"], QJsonValue("running"));
    fixture.patch({Object{{"op", "replace"},
        {"path", Array{"turns", 0, "items", 0, "text"}}, {"value", "after"}}}, 0, 1);
    QTRY_VERIFY(agent->dirtyThreads.contains("thread-test"));
    // An event received during maintenance must take precedence over reuse.
    agent->watch("thread-test", false, true);
    thread = agent->snapshot["threads"].toObject()["thread-test"].toObject();
    QCOMPARE(thread["turns"].toArray()[0].toObject()["items"].toArray()[0].toObject()["text"], QJsonValue("after"));
    QCOMPARE(fixture.followStarts, 1);
    QCOMPARE(fixture.followStops, 0);
    const auto requests = read(temp.path() + "/requests.jsonl");
    QVERIFY(!requests.contains("thread/turns/list"));
    QVERIFY(!requests.contains("thread/resume"));
  }
  void backgroundIdleReadsReuseBodiesAndDetectRolloutChanges() {
    const auto turn = [](const QString &text) {
      return Object{{"id", "turn"}, {"status", "completed"},
        {"items", Array{Object{{"id", "answer"}, {"type", "agentMessage"}, {"text", text}}}}};
    };
    setFixture({{"turns", Array{turn("before")}}});
    agent->watch("thread-test");
    QVERIFY(agent->idleReads.contains("thread-test"));
    const auto before = agent->snapshot["threads"].toObject()["thread-test"].toObject();
    sql(agent->journal, "INSERT INTO queued_messages(id,thread_id,text,images,created_at,status) VALUES(?,?,?,?,?,?)",
        {"queued-test", "thread-test", "queued input", "[]", now(), "queued"});
    for (int i = 0; i < 3; ++i)
      agent->watch("thread-test", false, true);
    auto thread = agent->snapshot["threads"].toObject()["thread-test"].toObject();
    QCOMPARE(thread["turns"], before["turns"]);
    QCOMPARE(thread["queuedMessages"].toArray().size(), 1);
    auto requests = read(temp.path() + "/requests.jsonl");
    QCOMPARE(requests.count("\"method\":\"thread/turns/list\""), 1);
    QCOMPARE(requests.count("\"method\":\"thread/read\""), 4);
    // Keep updatedAt identical: same-second writes must still be noticed.
    auto next = fixtureState();
    next["turns"] = Array{turn("after")};
    save(temp.path() + "/fixture.json", json(next));
    QFile rollout(next["thread"].toObject()["path"].toString());
    QVERIFY(rollout.open(QIODevice::Append));
    rollout.write("\n");
    rollout.close();
    agent->watch("thread-test", false, true);
    thread = agent->snapshot["threads"].toObject()["thread-test"].toObject();
    QCOMPARE(thread["turns"].toArray()[0].toObject()["items"].toArray()[0].toObject()["text"], QJsonValue("after"));
    requests = read(temp.path() + "/requests.jsonl");
    QCOMPARE(requests.count("\"method\":\"thread/turns/list\""), 2);
    QVERIFY(!requests.contains("thread/resume"));
  }
  void backgroundDesktopDiscoveryReplacesFallbackPreview() {
    agent->watch("thread-test");
    QVERIFY(agent->idleReads.contains("thread-test"));
    auto state = raw();
    state["title"] = "Desktop title";
    DesktopFixture fixture(state);
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "auto";
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QTRY_VERIFY(agent->desktop->watched.value("thread-test").compatible);
    agent->watch("thread-test", false, true);
    QCOMPARE(agent->snapshot["threads"].toObject()["thread-test"].toObject()["title"], QJsonValue("Desktop title"));
    QVERIFY(!agent->idleReads.contains("thread-test"));
  }
  void backgroundIdleReadsRevalidateAndNotificationsInvalidate() {
    agent->watch("thread-test");
    QVERIFY(agent->idleReads.contains("thread-test"));
    agent->watch("thread-test", false, true);
    QCOMPARE(read(temp.path() + "/requests.jsonl").count("\"method\":\"thread/turns/list\""), 1);
    agent->idleReads["thread-test"].verifiedAt -= 60001;
    agent->watch("thread-test", false, true);
    QCOMPARE(read(temp.path() + "/requests.jsonl").count("\"method\":\"thread/turns/list\""), 2);
    emit agent->rpc->notification("turn/diff/updated", {{"threadId", "thread-test"},
        {"turnId", "turn"}, {"diff", "changed"}});
    QVERIFY(!agent->idleReads.contains("thread-test"));
    agent->watch("thread-test", false, true);
    QCOMPARE(read(temp.path() + "/requests.jsonl").count("\"method\":\"thread/turns/list\""), 3);
    agent->backgroundThreads.insert("thread-test");
    agent->forgetThreadCache("thread-test");
    QVERIFY(!agent->idleReads.contains("thread-test"));
    QVERIFY(!agent->backgroundThreads.contains("thread-test"));
  }
  void backgroundSchedulerPrioritizesChanges() {
    agent->watch("thread-test");
    agent->paused = true;
    agent->lastScan = agent->lastCatalog = agent->lastProjectUsage =
        agent->lastRelease = agent->lastStatus = now();
    agent->backgroundThreads.insert("thread-test");
    agent->queueThreadUpdate("thread-test");
    agent->tick();
    QCOMPARE(read(temp.path() + "/requests.jsonl").count("\"method\":\"thread/turns/list\""), 2);
    QVERIFY(agent->backgroundThreads.isEmpty());
    QVERIFY(agent->dirtyThreads.isEmpty());
    agent->lastScan = 0;
    agent->tick();
    QCOMPARE(read(temp.path() + "/requests.jsonl").count("\"method\":\"thread/turns/list\""), 2);
    QVERIFY(agent->lastScan > 0);
    // Continuous changes in another chat cannot indefinitely delay maintenance.
    agent->backgroundThreads.insert("thread-test");
    for (int i = 0; i < 4; ++i) {
      agent->queueThreadUpdate("other-thread");
      agent->tick();
    }
    QVERIFY(!agent->backgroundThreads.contains("thread-test"));
  }
  void backgroundReadsWithoutStableIdleSource_data() {
    QTest::addColumn<bool>("active");
    QTest::newRow("active") << true;
    QTest::newRow("missing-rollout") << false;
  }
  void backgroundReadsWithoutStableIdleSource() {
    QFETCH(bool, active);
    auto state = fixtureState();
    auto thread = state["thread"].toObject();
    if (active)
      thread["status"] = Object{{"type", "active"}};
    else
      thread["path"] = temp.path() + "/missing.jsonl";
    state["thread"] = thread;
    save(temp.path() + "/fixture.json", json(state));
    agent->watch("thread-test");
    agent->watch("thread-test", false, true);
    QCOMPARE(read(temp.path() + "/requests.jsonl").count("\"method\":\"thread/turns/list\""), 2);
    QVERIFY(!agent->idleReads.contains("thread-test"));
  }
  void desktopV13CanonicalTextPatches() {
    auto state = raw();
    state.remove("turns");
    const Object item{{"id", "answer"}, {"type", "agentMessage"},
                      {"phase", "final_answer"}, {"text", "Before"}};
    const Object turn{{"turnId", "turn"}, {"status", "completed"}, {"items", Array{item}}};
    const Object island{{"entries", Array{Object{{"value", "turn-key"}}}}};
    const Object history{{"entitiesByKey", Object{{"turn-key", turn}}}, {"islands", Array{island}}};
    state["turnHistory"] = Object{{"kind", "canonical"}, {"history", history}};
    DesktopFixture fixture(state);
    fixture.stateVersion = 13;
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "auto";
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QTRY_VERIFY(agent->desktop->watched.value("thread-test").compatible);
    agent->watch("thread-test");
    auto displayed = [&]() -> QJsonValue { return agent->snapshot["threads"].toObject()["thread-test"].toObject()
        ["turns"].toArray().last().toObject()["items"].toArray().last().toObject()["text"]; };
    QCOMPARE(displayed(), QJsonValue("Before"));
    const Object replacement{{"op", "replace"}, {"value", "After"},
        {"path", Array{"turnHistory", "history", "entitiesByKey", "turn-key", "items", 0, "text"}}};
    const Object hint{{"key", Object{{"entityKey", "turn-key"}}}};
    const Object change{{"type", "patches"}, {"baseRevision", 0}, {"revision", 1},
                        {"patches", Array{replacement}}, {"acceptedTextChanges", Array{hint}}};
    fixture.send({{"type", "broadcast"}, {"method", "thread-stream-state-changed"},
        {"sourceClientId", fixture.owner}, {"version", 13},
        {"params", Object{{"conversationId", "thread-test"}, {"hostId", "local"}, {"change", change}}}});
    QTRY_COMPARE(agent->desktop->watched.value("thread-test").revision, 1);
    agent->watch("thread-test");
    QCOMPARE(displayed(), QJsonValue("After"));
    QVERIFY(agent->desktopThreads.contains("thread-test"));
    QVERIFY(agent->desktop->watched.value("thread-test").compatible);
    QCOMPARE(fixture.followStarts, 1);
    QCOMPARE(fixture.followStops, 0);
  }
  void permissions() {
    auto preset = permissionPreset("ask", {temp.path()});
    auto permission = permissionSettings(preset);
    QCOMPARE(permission["mode"], QJsonValue("ask"));
    QCOMPARE(permission["fingerprint"].toString().size(), 64);
    QVERIFY(permissionSettings(
                permissionPreset("full-access", {}))["fingerprint"] !=
            permission["fingerprint"]);
  }
  void approvalBoundaries() {
    Object request{{"mode", "form"},
                   {"serverName", "browser"},
                   {"requestedSchema",
                    Object{{"type", "object"}, {"properties", Object{}}}},
                   {"_meta", Object{{"origin", "https://example.test/path"},
                                    {"persist", Array{"session"}}}}};
    QCOMPARE(approval(request)["target"], QJsonValue("https://example.test"));
    QVERIFY_EXCEPTION_THROWN(approvalResponse(request, "decline", "session"),
                             Error);
    auto meta = request["_meta"].toObject();
    meta["executionBound"] = true;
    request["_meta"] = meta;
    QVERIFY(approval(request).isEmpty());
  }
  void publicAgentActivityKinds() {
    for (const auto &kind : QStringList{"started", "interacted", "interrupted", "completed", "future-kind"}) {
      Object event{{"id", "agent-event"}, {"type", "subAgentActivity"},
                   {"agentThreadId", "child"}, {"agentPath", "/root/Linnaeus"},
                   {"kind", kind}};
      Object turn{{"id", "turn"}, {"status", "inProgress"}, {"items", Array{event}}};
      auto thread = raw();
      thread["turns"] = Array{turn};
      auto live = normalizeThread(thread, 1)["turns"].toArray()[0].toObject()["items"].toArray()[0].toObject();
      auto history = normalizeTurn(turn, true, "parent")["items"].toArray()[0].toObject();
      for (const auto &item : {live, history}) {
        if (kind == "future-kind") QVERIFY(!item.contains("agentActivity"));
        else QCOMPARE(item["agentActivity"], QJsonValue(kind));
        QVERIFY(!item.contains("kind"));
      }
    }
    auto thread = raw();
    thread["turns"] = Array{Object{{"id", "turn"}, {"items", Array{
      Object{{"id", "done"}, {"type", "subAgentActivity"}, {"agentThreadId", "child"}, {"kind", "completed"}},
      Object{{"id", "message"}, {"type", "subAgentActivity"}, {"agentThreadId", "child"}, {"kind", "interacted"}}
    }}}};
    QCOMPARE(normalizeThread(thread, 1)["subAgents"].toArray()[0].toObject()["status"], QJsonValue("completed"));
  }
  void normalizeUserAndTiming() {
    auto thread = raw();
    Object turn{
        {"id", "turn"},
        {"status", "completed"},
        {"startedAt", 100},
        {"completedAt", 102},
        {"items", Array{Object{{"id", "u"},
                               {"type", "userMessage"},
                               {"content", Array{Object{{"type", "text"},
                                                        {"text", "你好"}}}}},
                        Object{{"id", "a"},
                               {"type", "agentMessage"},
                               {"phase", "final_answer"},
                               {"text", "done"}}}}};
    thread["turns"] = Array{turn};
    auto output = normalizeThread(thread, 1);
    auto t = output["turns"].toArray()[0].toObject();
    QCOMPARE(t["startedAtMs"], QJsonValue(100000));
    QCOMPARE(t["completedAtMs"], QJsonValue(102000));
    QCOMPARE(t["items"].toArray()[0].toObject()["text"],
             QJsonValue(QString::fromUtf8("你好")));
    QCOMPARE(t["items"].toArray()[1].toObject()["phase"],
             QJsonValue("final_answer"));
  }
  void stableFollowUpClientIdentity() {
    const Array variants{
      Object{{"id", "temporary"}, {"type", "steeringUserMessage"}, {"status", "pending"}, {"clientUserMessageId", "submission"}},
      Object{{"id", "temporary"}, {"type", "steeringUserMessage"}, {"status", "accepted"}, {"serverUserMessageId", "server"}, {"serverClientUserMessageId", "submission"}},
      Object{{"id", "server"}, {"type", "userMessage"}, {"clientId", "submission"}}
    };
    for (const auto &variant : variants) {
      auto entry = variant.toObject(); entry["text"] = "Follow up";
      Object source{{"id", "turn"}, {"items", Array{entry}}};
      for (bool history : {false, true}) {
        auto item = normalizeTurn(source, history, "thread")["items"].toArray()[0].toObject();
        QCOMPARE(item["clientMessageId"], QJsonValue("submission"));
        QCOMPARE(item["id"], QJsonValue(entry["status"] == "accepted" ? "server" : entry["id"].toString()));
      }
    }
  }
  void preservesPromptWhenTruncating() {
    auto thread = raw();
    Array items{Object{{"id", "prompt"},
                       {"type", "userMessage"},
                       {"content", Array{Object{{"text", "keep me"}}}}}};
    for (int n = 0; n < 40; ++n)
      items.append(Object{{"id", QString::number(n)},
                          {"type", "commandExecution"},
                          {"aggregatedOutput", QString(20000, 'x')}});
    thread["turns"] = Array{
        Object{{"id", "turn"}, {"status", "completed"}, {"items", items}}};
    auto out = normalizeThread(thread, 0);
    QVERIFY(json(out).size() <= 256 * 1024);
    auto visible = out["turns"].toArray()[0].toObject()["items"].toArray();
    bool found = false;
    for (const auto &v : visible)
      found |= v.toObject()["id"] == "prompt";
    QVERIFY(found);
  }
  void incompleteActiveTurnIdentity() {
    auto thread = raw();
    thread["threadRuntimeStatus"] = Object{{"type", "active"}};
    const Array identities{Object{}, Object{{"turnId", QJsonValue::Null}},
                           Object{{"turnId", ""}}, Object{{"id", ""}},
                           Object{{"turnId", ""}, {"id", "fallback"}},
                           Object{{"turnId", "current"}, {"id", "legacy"}},
                           Object{{"turnId", QString(161, 'x')}}};
    const Array expected{QJsonValue::Null, QJsonValue::Null, QJsonValue::Null,
                         QJsonValue::Null, "fallback", "current", QJsonValue::Null};
    for (int i = 0; i < identities.size(); ++i) {
      auto turn = identities[i].toObject();
      turn["status"] = "inProgress";
      turn["items"] = Array{};
      thread["turns"] = Array{Object{{"id", "previous"}, {"status", "inProgress"}}, turn};
      auto out = normalizeThread(thread, 0);
      QCOMPARE(out["status"], QJsonValue("active"));
      QCOMPARE(out["activeTurnId"], expected[i]);
      QVERIFY(!out["turns"].toArray().last().toObject()["id"].toString().isEmpty());
    }
    thread["turns"] = Array{Object{{"id", "current"}, {"status", "inProgress"}}};
    QCOMPARE(normalizeThread(thread, 1)["activeTurnId"], QJsonValue("current"));
    thread["threadRuntimeStatus"] = Object{{"type", "idle"}};
    QVERIFY(normalizeThread(thread, 2)["activeTurnId"].isNull());
  }
  void asyncQuestions() {
    auto thread = raw();
    thread["threadRuntimeStatus"] = Object{{"type", "active"}};
    thread["turns"] = Array{
        Object{{"id", "turn"},
               {"status", "inProgress"},
               {"items",
                Array{Object{{"id", "question"},
                             {"type", "agentMessage"},
                             {"questions",
                              Array{Object{{"title", "Which?"},
                                           {"options", Array{"A", "B"}}}}}}}}}};
    auto out = normalizeThread(thread, 0);
    auto requests = out["requests"].toArray();
    QCOMPARE(requests.size(), 1);
    auto answer = asyncAnswer(requests[0].toObject(),
                              {{"0", Object{{"answers", Array{"A"}}}}});
    QVERIFY(answer.contains("request_user_input_async"));
    QVERIFY_EXCEPTION_THROWN(
        asyncAnswer(requests[0].toObject(),
                    {{"unknown", Object{{"answers", Array{"A"}}}}}),
        Error);
  }
  void savedContextAndRoots() {
    auto source = fixtureState()["thread"].toObject();
    auto saved = agent->savedContext(source);
    QCOMPARE(saved["runtimeWorkspaceRoots"].toArray(), Array{temp.path()});
    QCOMPARE(saved["approvalPolicy"], QJsonValue("on-request"));
  }
  void rejectsWrongMetadata() {
    auto source = fixtureState()["thread"].toObject();
    source["id"] = "other";
    QVERIFY_EXCEPTION_THROWN(agent->savedContext(source), Error);
  }
  void rejectsOutsideRollout() {
    auto source = fixtureState()["thread"].toObject();
    source["path"] = temp.path() + "/outside.jsonl";
    save(source["path"].toString(), "{}\n");
    QVERIFY_EXCEPTION_THROWN(agent->savedContext(source), Error);
  }
  void journalDoesNotResend() {
    auto cmd = command("runtime.refresh");
    agent->processCommand(cmd);
    agent->processCommand(cmd);
    auto rows = sql(agent->journal, "SELECT COUNT(*) FROM native_commands");
    QVERIFY(rows.next());
    QCOMPARE(rows.value(0).toInt(), 1);
    auto result = sql(agent->journal, "SELECT result FROM native_commands");
    QVERIFY(result.next());
    QCOMPARE(parse(result.value(0).toByteArray()).toObject()["status"],
             QJsonValue("succeeded"));
    auto reused = cmd;
    reused["payload"] =
        Object{{"type", "thread.watch"}, {"threadId", "unrelated"}};
    agent->processCommand(reused);
    QCOMPARE(sql(agent->journal, "SELECT COUNT(*) FROM native_commands")
                 .lastError()
                 .type(),
             QSqlError::NoError);
  }
  void staleCommandNeverExecutes() {
    auto cmd = command();
    cmd["expectedEpoch"] = "stale";
    agent->processCommand(cmd);
    QVERIFY(!agent->rpc);
    auto q = sql(agent->journal, "SELECT result FROM native_commands");
    QVERIFY(q.next());
    QCOMPARE(parse(q.value(0).toByteArray()).toObject()["code"],
             QJsonValue("stale-device-epoch"));
  }
  void writerConflictDoesNotSend() {
    setFixture({{"rejectWriter", true}});
    agent->refreshCatalog();
    try {
      agent->execute(command());
      QFAIL("resume conflict must fail");
    } catch (const Error &e) {
      QCOMPARE(e.code, QString("thread-writer-busy"));
      QVERIFY(!e.uncertain);
    }
    auto requests = read(temp.path() + "/requests.jsonl");
    QVERIFY(!requests.contains("turn/start"));
  }
  void uncertainStartNotResent() {
    setFixture({{"disconnectOnStart", true}});
    agent->refreshCatalog();
    auto cmd = command();
    agent->processCommand(cmd);
    auto q = sql(agent->journal, "SELECT result FROM native_commands");
    QVERIFY(q.next());
    QCOMPARE(parse(q.value(0).toByteArray()).toObject()["status"],
             QJsonValue("unknown"));
    auto before = read(temp.path() + "/requests.jsonl");
    agent->processCommand(cmd);
    QCOMPARE(read(temp.path() + "/requests.jsonl"), before);
  }
  void completionBeforeAckDoesNotRemainBusy_data() {
    QTest::addColumn<bool>("startEarly");
    QTest::newRow("completion-only") << false;
    QTest::newRow("start-and-completion") << true;
  }
  void completionBeforeAckDoesNotRemainBusy() {
    QFETCH(bool, startEarly);
    setFixture({{"completeEarly", true}, {"startEarly", startEarly}});
    agent->refreshCatalog();
    auto result = agent->execute(command());
    QCOMPARE(result["turnId"], QJsonValue("turn-new"));
    QVERIFY(!agent->busyTurns.contains("turn-new"));
    QVERIFY(agent->completedTurns.isEmpty());
    QCOMPARE(agent->pendingStarts, 0);
  }
  void activeRefreshDeferred() {
    agent->ensureRpc();
    auto previous = agent->rpc;
    agent->busyTurns.insert("busy");
    QCOMPARE(agent->refresh(true), QString("deferred"));
    QCOMPARE(agent->rpc, previous);
  }
  void newThreadRefreshDeferred() {
    agent->ensureRpc();
    agent->newThreads.insert("new");
    QCOMPARE(agent->refresh(true), QString("deferred"));
  }
  void pendingApprovalReleaseDeferred() {
    agent->ensureRpc();
    agent->owned.insert("thread-test");
    agent->pendingRequests["approval"] = {{"id", "approval"}};
    QCOMPARE(agent->release(true)["released"], QJsonValue(0));
  }
  void idleReleaseRecyclesOwnRuntime() {
    agent->ensureRpc();
    auto previous = agent->rpc;
    agent->owned.insert("thread-test");
    agent->acquired["thread-test"] = now() - 10000;
    QCOMPARE(agent->release(true)["released"], QJsonValue(1));
    QVERIFY(agent->rpc != previous);
    QVERIFY(agent->owned.isEmpty());
  }
  void failedReplacementKeepsRuntime() {
    agent->ensureRpc();
    auto previous = agent->rpc;
    agent->settings["codexBinary"] = temp.path() + "/missing.exe";
    QVERIFY_EXCEPTION_THROWN(agent->refresh(true), Error);
    QCOMPARE(agent->rpc, previous);
    QVERIFY(previous->connected());
  }
  void pauseKeepsLocalTaskAlive() {
    agent->ensureRpc();
    agent->busyTurns.insert("busy");
    auto previous = agent->rpc;
    agent->pause();
    QVERIFY(agent->paused);
    QCOMPARE(agent->rpc, previous);
    QVERIFY(previous->connected());
    QVERIFY(agent->busyTurns.contains("busy"));
  }
  void fileOnlyFromObservedMessage() {
    auto path = temp.path() + "/report.txt";
    save(path, "hello");
    Object request{{"threadId", "thread-test"}, {"path", path}};
    QVERIFY_EXCEPTION_THROWN(agent->readFile(request), Error);
    agent->observeFiles(
        "thread-test",
        {{"items", Array{Object{{"type", "agentMessage"},
                                {"text", "[report](<" + path + ">)"}}}}});
    auto info = agent->readFile(request);
    request["version"] = info["version"];
    request["offset"] = 0;
    QCOMPARE(QByteArray::fromBase64(
                 agent->readFile(request)["base64"].toString().toLatin1()),
             QByteArray("hello"));
    save(path, "changed contents");
    QVERIFY_EXCEPTION_THROWN(agent->readFile(request), Error);
  }
  void localCitationAliases_data() {
    QTest::addColumn<QString>("format");
    for (const auto &format : {"native", "drive-prefix", "backslashes",
                               "encoded", "file-url", "localhost-url",
                               "line-anchor", "line-column"})
      QTest::newRow(format) << QString(format);
  }
  void localCitationAliases() {
    QFETCH(QString, format);
    auto citation = [&](QString path) {
      if (format == "drive-prefix") {
#ifdef Q_OS_WIN
        path.prepend('/');
#endif
      } else if (format == "backslashes") {
        path.replace('/', '\\');
      } else if (format == "encoded") {
        path = QString::fromLatin1(QUrl::toPercentEncoding(path, "/:()"));
      } else if (format == "file-url" || format == "localhost-url") {
        auto url = QUrl::fromLocalFile(path);
        if (format == "localhost-url")
          url.setHost("localhost");
        path = url.toString(QUrl::FullyEncoded);
      } else if (format == "line-anchor") {
        path += "#L12-L15";
      } else if (format == "line-column") {
        path += ":12:3";
      }
      return path;
    };
    auto path = temp.path() + QString::fromUtf8("/中文 file (1).txt");
    save(path, "citation contents");
    agent->observeFiles(
        "thread-test",
        {{"items", Array{Object{{"type", "agentMessage"},
                                {"text", "[File](<" + citation(path) + ">)"}}}}});
    Object request{{"threadId", "thread-test"}, {"path", path}};
    auto info = agent->readFile(request);
    QCOMPARE(info["size"].toInt(), 17);
    request["version"] = info["version"];
    request["offset"] = 0;
    QCOMPARE(QByteArray::fromBase64(
                 agent->readFile(request)["base64"].toString().toLatin1()),
             QByteArray("citation contents"));
    request["threadId"] = "other-thread";
    QVERIFY_EXCEPTION_THROWN(agent->readFile(request), Error);

    auto imagePath = temp.path() + QString::fromUtf8("/中文 image (1).png");
    save(imagePath, QByteArray::fromHex(
                        "89504e470d0a1a0a00000000000000000000000000000000"));
    auto refs = agent->registerImages(
        "thread-test", {{"type", "agentMessage"},
                        {"text", "![Image](<" + citation(imagePath) + ">)"}});
    QCOMPARE(refs.size(), 1);
    QCOMPARE(agent->readImage("thread-test", refs[0].toObject()["id"].toString())
                 ["mimeType"], QJsonValue("image/png"));
  }
  void literalPercentFileNames() {
    auto path = temp.path() + "/literal%20%23L12.txt";
    save(path, "literal percent");
    auto citation = QString::fromLatin1(QUrl::toPercentEncoding(path, "/:"));
    agent->observeFiles(
        "thread-test",
        {{"items", Array{Object{{"type", "agentMessage"},
                                {"text", "[File](" + citation + ")"}}}}});
    QCOMPARE(agent->readFile({{"threadId", "thread-test"}, {"path", path}})
                 ["name"], QJsonValue("literal%20%23L12.txt"));
    auto imagePath = temp.path() + "/image 100%.png";
    save(imagePath, QByteArray::fromHex(
                        "89504e470d0a1a0a00000000000000000000000000000000"));
    auto refs = agent->registerImages(
        "thread-test", {{"type", "agentMessage"},
                        {"text", "![Image](<" + imagePath + ">)"}});
    QCOMPARE(refs.size(), 1);
    QVERIFY(!agent->readImage("thread-test", refs[0].toObject()["id"].toString())
                 .isEmpty());
  }
  void visualizationPreviewFile() {
    auto path = temp.path() + QString::fromUtf8("/中文 dashboard (1).html");
    const QByteArray html("<button>Preview fixture</button>");
    save(path, html);
    const auto marker = QString::fromUtf8("visualize") +
                        QString::fromUtf8(json(Object{{"path", path},
                                                       {"mode", "wide"}})) +
                        QString::fromUtf8("");
    Object turn{{"items", Array{Object{{"type", "agentMessage"},
                                       {"text", marker}}}}};
    agent->observeFiles("thread-test", turn);
    Object request{{"threadId", "thread-test"}, {"path", path}};
    Object info;
    try { info = agent->readFile(request); }
    catch (const Error &e) { QFAIL(qPrintable(e.code)); }
    QCOMPARE(info["size"].toInt(), html.size());
    request["version"] = info["version"];
    request["offset"] = 0;
    QCOMPARE(QByteArray::fromBase64(
                 agent->readFile(request)["base64"].toString().toLatin1()), html);
    const auto asset = QString::fromUtf8("资源/main.js");
    QVERIFY(QDir().mkpath(temp.path() + "/资源"));
    save(temp.filePath(asset), "export default 42;");
    Object dependency{{"threadId", "thread-test"}, {"path", path}, {"previewAsset", asset}};
    const auto module = agent->readFile(dependency);
    QCOMPARE(module["name"].toString(), QString("main.js"));
    dependency["version"] = module["version"];
    dependency["offset"] = 0;
    QCOMPARE(QByteArray::fromBase64(agent->readFile(dependency)["base64"].toString().toLatin1()), QByteArray("export default 42;"));
    dependency["threadId"] = "other-thread";
    QVERIFY_EXCEPTION_THROWN(agent->readFile(dependency), Error);
    dependency["threadId"] = "thread-test";
    for (const auto &invalid : {"../main.js", ".private/config.json", "logs.txt", "C:/outside.js"}) {
      dependency["previewAsset"] = invalid;
      QVERIFY_EXCEPTION_THROWN(agent->readFile(dependency), Error);
    }
    request["threadId"] = "other-thread";
    QVERIFY_EXCEPTION_THROWN(agent->readFile(request), Error);

    auto codeOnly = turn;
    codeOnly["items"] = Array{Object{{"type", "agentMessage"},
                                    {"text", "```text\n" + marker + "\n```"}}};
    agent->observeFiles("code-only", codeOnly);
    QVERIFY(!agent->fileSources["code-only"].contains(path));

    // Both live desktop updates and paginated history use observeFiles after
    // normalization. Exercise each entry point with fresh authorization state.
    auto source = raw();
    Object sourceTurn{{"id", "preview-turn"}, {"turnId", "preview-turn"},
                       {"status", "completed"}};
    sourceTurn["items"] = Array{Object{{"id", "preview-message"},
                                       {"type", "agentMessage"},
                                       {"text", marker}}};
    source["turns"] = Array{sourceTurn};
    agent->fileSources.clear();
    agent->rawThreads["thread-test"] = source;
    agent->updateThread("thread-test");
    QVERIFY(agent->fileSources["thread-test"].contains(path));
    agent->fileSources.clear();
    setFixture({{"turns", Array{sourceTurn}}});
    auto history = agent->history("thread-test", QJsonValue::Null);
    QCOMPARE(history["turns"].toArray().size(), 1);
    QVERIFY(agent->fileSources["thread-test"].contains(path));
  }
  void realVisualizationPreviewReadProbe() {
    const auto fixture = qEnvironmentVariable("CODEXER_PREVIEW_READ_PROBE");
    if (fixture.isEmpty())
      QSKIP("Read-only real preview probe requires explicit fixture path");
    const auto value = parse(read(fixture)).toObject();
    const auto path = value["path"].toString();
    const auto id = value["threadId"].toString();
    QVERIFY(!path.isEmpty() && !id.isEmpty());
    agent->observeFiles(id, {{"items", Array{Object{{"type", "agentMessage"},
                                                   {"text", value["text"]}}}}});
    Object request{{"threadId", id}, {"path", path}};
    auto info = agent->readFile(request);
    request["version"] = info["version"];
    request["offset"] = 0;
    auto file = agent->readFile(request);
    const auto bytes = QByteArray::fromBase64(file["base64"].toString().toLatin1());
    QCOMPARE(bytes, read(path, 256 * 1024));
    save(fixture + ".result.json", json(Object{{"threadId", id}, {"path", path},
         {"bytes", bytes.size()}, {"sha256", hash(bytes)}, {"readOnly", true}}));
  }
  void imagesScopedToThread() {
    QByteArray bytes =
        QByteArray::fromHex("89504e470d0a1a0a00000000000000000000000000000000");
    auto path = temp.path() + "/image.png";
    save(path, bytes);
    auto refs = agent->registerImages(
        "thread-test",
        {{"type", "agentMessage"}, {"text", "![image](<" + path + ">)"}});
    QCOMPARE(refs.size(), 1);
    auto id = refs[0].toObject()["id"].toString();
    QCOMPARE(agent->readImage("thread-test", id)["mimeType"],
             QJsonValue("image/png"));
    QVERIFY_EXCEPTION_THROWN(agent->readImage("other", id), Error);
  }
  void mediaInputs_data() {
    QTest::addColumn<QString>("scenario");
    for (const auto &name : {"valid", "bad-hash", "truncated", "too-large", "runtime-refresh"})
      QTest::newRow(name) << QString(name);
  }
  void mediaInputs() {
    QFETCH(QString, scenario);
    agent->dataDirectory = temp.path() + "/media-" + uuid();
    QTcpServer http;
    QVERIFY(http.listen(QHostAddress::LocalHost, 0));
    agent->credentials["relayUrl"] = "http://127.0.0.1:" + QString::number(http.serverPort());
    const QByteArray bytes(21 * 1024 * 1024, 'v');
    const auto aid = QString(64, 'a');
    Object ref{{"id", aid}, {"name", "录屏 原始.MP4"}, {"mimeType", "application/octet-stream"},
               {"size", bytes.size()}, {"sha256", scenario == "bad-hash" ? QString(64, 'b') : hash(bytes)}};
    if (scenario == "too-large") ref["size"] = double(MaxVideoBytes + 1);
    int downloads = 0, imageReads = 0;
    bool available = true;
    connect(&http, &QTcpServer::newConnection, &http, [&] {
      auto peer = http.nextPendingConnection();
      auto handler = std::make_shared<QMetaObject::Connection>();
      *handler = connect(peer, &QTcpSocket::readyRead, peer, [&, peer, handler] {
        const auto request = peer->peek(peer->bytesAvailable());
        if (!request.contains("\r\n\r\n")) return;
        disconnect(*handler);
        peer->readAll();
        QByteArray body;
        if (request.contains("/images/")) {
          ++imageReads;
          body = json(Object{{"name", "picture.png"}, {"mimeType", "image/png"},
              {"base64", "iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+aS1sAAAAASUVORK5CYII="}});
        } else if (request.contains("?info=1")) body = json(ref);
        else { ++downloads; body = bytes; }
        const auto length = body.size();
        if (!available) body.clear();
        peer->write("HTTP/1.1 " + QByteArray(available ? "200 OK" : "404 Not Found") +
                    "\r\nContent-Length: " + QByteArray::number(length) + "\r\nConnection: close\r\n\r\n");
        if (!request.contains("?info=1") && !request.contains("/images/")) {
          if (scenario == "truncated") body.chop(1);
          if (scenario == "runtime-refresh") {
            peer->write(body.left(65536));
            QTimer::singleShot(50, peer, [&] { ++agent->remoteGeneration; });
            return;
          }
        }
        peer->write(body);
        peer->disconnectFromHost();
        connect(peer, &QTcpSocket::disconnected, peer, &QObject::deleteLater);
      });
    });
    if (scenario != "valid") {
      QVERIFY_EXCEPTION_THROWN(agent->inputs("thread-test", {}, {aid}), Error);
      QVERIFY(!QFileInfo::exists(agent->dataDirectory + "/attachments/" + hash(QByteArray("thread-test")) + '/' + aid + "/reference.json"));
      if (scenario == "too-large") QCOMPARE(downloads, 0);
      return;
    }
    Array images;
    for (int i = 0; i < 20; ++i) images.append(QString::number(i, 16).rightJustified(64, '0'));
    const auto inputs = agent->inputs("thread-test", images, {aid});
    QCOMPARE(inputs.size(), 21);
    QCOMPARE(imageReads, 20);
    QCOMPARE(downloads, 1);
    for (int i = 0; i < 20; ++i) {
      const auto input = inputs[i].toObject();
      QCOMPARE(input["type"], QJsonValue("localImage"));
      QVERIFY(QFileInfo::exists(input["path"].toString()));
    }
    const auto local = QRegularExpression("\\]\\(<(.+)>\\)").match(inputs.last().toObject()["text"].toString()).captured(1);
    QCOMPARE(read(local, bytes.size()), bytes);
    available = false;
    QCOMPARE(agent->inputs("thread-test", {}, {aid}).size(), 1);
    QCOMPARE(downloads, 1); // Validated cached originals do not need the Relay again.
    save(local, QByteArray(bytes.size(), 'x'));
    QVERIFY_EXCEPTION_THROWN(agent->inputs("thread-test", {}, {aid}), Error);
    images.append(QString(64, 'f'));
    QVERIFY_EXCEPTION_THROWN(agent->inputs("thread-test", images, {}), Error);
  }
  void firstConnectionAfterLoadingServerLimit_data() {
    QTest::addColumn<int>("limit");
    QTest::newRow("legacy-no-limit") << 0;
    QTest::newRow("default-limit") << 20;
    QTest::newRow("extended-limit") << 30;
  }
  void firstConnectionAfterLoadingServerLimit() {
    QFETCH(int, limit);
    agent->snapshot = {};
    agent->status();
    QVERIFY(agent->snapshot.isEmpty());
    agent->applyThreadLimit(limit ? QJsonValue(limit) : QJsonValue(QJsonValue::Undefined));
    QVERIFY(agent->snapshot.isEmpty());
    QTcpServer http;
    QWebSocketServer websocket("Synthetic", QWebSocketServer::NonSecureMode);
    QVERIFY(http.listen(QHostAddress::LocalHost, 0));
    QList<Object> received;
    connect(&websocket, &QWebSocketServer::newConnection, &websocket, [&] {
      auto peer = websocket.nextPendingConnection();
      connect(peer, &QWebSocket::textMessageReceived, &websocket, [&](QString text) {
        received.append(parse(text.toUtf8()).toObject());
      });
      Object welcome{{"type", "device.welcome"}, {"features", Array{"catalog"}}};
      if (limit) welcome["threadLimit"] = limit;
      peer->sendTextMessage(QString::fromUtf8(json(welcome)));
    });
    connect(&http, &QTcpServer::newConnection, &http, [&] {
      auto peer = http.nextPendingConnection();
      auto handler = std::make_shared<QMetaObject::Connection>();
      *handler = connect(peer, &QTcpSocket::readyRead, peer, [&, peer, handler] {
        const auto request = peer->peek(peer->bytesAvailable());
        if (!request.contains("\r\n\r\n")) return;
        disconnect(*handler);
        if (request.startsWith("GET /v1/ws/device ")) {
          websocket.handleConnection(peer);
          return;
        }
        peer->readAll();
        Object result{{"release", QJsonValue::Null}};
        if (request.startsWith("GET /v1/agent/")) {
          result = {{"active", true}};
          if (limit) result["threadLimit"] = limit;
        }
        const auto body = json(result);
        peer->write("HTTP/1.1 200 OK\r\nContent-Length: " + QByteArray::number(body.size()) +
                    "\r\nConnection: close\r\n\r\n" + body);
        peer->disconnectFromHost();
        connect(peer, &QTcpSocket::disconnected, peer, &QObject::deleteLater);
      });
    });
    agent->credentials["relayUrl"] = "http://127.0.0.1:" + QString::number(http.serverPort());
    QString previousEpoch;
    for (int attempt = 0; attempt < 2; ++attempt) {
      received.clear();
      try {
        agent->connectAgent();
      } catch (const Error &error) {
        QFAIL(qPrintable(error.code));
      }
      QVERIFY(waitFor([&] { return !received.isEmpty(); }, 3000));
      QCOMPARE(received.first()["type"], QJsonValue("device.snapshot"));
      const auto state = received.first()["snapshot"].toObject();
      QCOMPARE(state["deviceId"], agent->credentials["deviceId"]);
      QCOMPARE(state["protocolVersion"], QJsonValue(1));
      QCOMPARE(state["agentVersion"], QJsonValue(CODEXER_AGENT_VERSION));
      QVERIFY(!state["hostname"].toString().isEmpty());
      QVERIFY(!state["epoch"].toString().isEmpty());
      QVERIFY(state["epoch"].toString() != previousEpoch);
      QVERIFY(state["threads"].isObject());
      QVERIFY(state["runtime"].toObject()["capabilities"].isObject());
      QVERIFY(!agent->paused);
      QCOMPARE(agent->threadLimit, limit ? limit : DefaultSyncedThreads);
      previousEpoch = state["epoch"].toString();
      agent->closeAgent();
      QVERIFY(agent->snapshot.isEmpty());
    }
  }
  void relaySnapshotAndReconnect() {
    const Object turn{{"id", "completed-turn"}, {"status", "completed"}, {"items", Array{}}};
    auto source = raw();
    source["turns"] = Array{turn};
    agent->rawThreads["thread-test"] = source;
    agent->updateThread("thread-test", false, false);
    QWebSocketServer server("Synthetic", QWebSocketServer::NonSecureMode);
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    agent->credentials["relayUrl"] =
        "http://127.0.0.1:" + QString::number(server.serverPort());
    QList<Object> received;
    QWebSocket *peer = nullptr;
    connect(&server, &QWebSocketServer::newConnection, &server, [&] {
      peer = server.nextPendingConnection();
      connect(peer, &QWebSocket::textMessageReceived, &server, [&](QString s) {
        received.append(parse(s.toUtf8()).toObject());
      });
    });
    agent->connectRelay();
    QVERIFY(waitFor([&] { return !received.isEmpty(); }, 3000));
    QCOMPARE(received.first()["type"], QJsonValue("device.snapshot"));
    const auto threads = received.first()["snapshot"].toObject()["threads"].toObject();
    const auto turns = threads["thread-test"].toObject()["turns"].toArray();
    QCOMPARE(turns.size(), 1);
    QVERIFY(!turns.first().toObject().contains("errors"));
    peer->sendTextMessage(QString::fromUtf8(json(Object{
        {"type", "device.welcome"},
        {"features", Array{"files", "previews", "catalog", "attachments"}}})));
    QVERIFY(waitFor([&] { return received.size() >= 3; }, 3000));
    QVERIFY(agent->snapshot["runtime"]
                .toObject()["capabilities"]
                .toObject()["attachments"]
                .toBool());
    agent->pause();
    QVERIFY(agent->paused);
  }

  void continueCommandThroughRelay_data() {
    QTest::addColumn<bool>("onDesktop");
    QTest::newRow("app-server") << false;
    QTest::newRow("desktop") << true;
  }
  void continueCommandThroughRelay() {
    QFETCH(bool, onDesktop);
    const auto stopped = Object{{"id", "stopped"}, {"status", "interrupted"},
                                {"items", Array{}}};
    std::unique_ptr<DesktopFixture> desktopFixture;
    if (onDesktop) {
      auto state = raw();
      state["turns"] = Array{stopped};
      desktopFixture = std::make_unique<DesktopFixture>(state);
      qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", desktopFixture->endpoint.toUtf8());
      agent->settings["runtime"] = "auto";
      agent->desktop->open(agent->settings);
      QVERIFY(agent->desktop->follow("thread-test"));
      QVERIFY(waitFor([&] { return agent->desktop->watched["thread-test"].compatible; }, 1000));
    } else {
      setFixture({{"turns", Array{stopped}}});
    }
    agent->refreshCatalog();
    agent->watch("thread-test");

    QWebSocketServer server("Synthetic", QWebSocketServer::NonSecureMode);
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    QList<Object> received;
    QWebSocket *peer = nullptr;
    connect(&server, &QWebSocketServer::newConnection, &server, [&] {
      peer = server.nextPendingConnection();
      connect(peer, &QWebSocket::textMessageReceived, &server, [&](QString text) {
        received.append(parse(text.toUtf8()).toObject());
      });
    });
    agent->credentials["relayUrl"] =
        "http://127.0.0.1:" + QString::number(server.serverPort());
    agent->connectRelay();
    QVERIFY(waitFor([&] { return !received.isEmpty(); }, 3000));
    auto cmd = command("turn.continue");
    cmd["payload"] = Object{{"type", "turn.continue"},
                            {"threadId", "thread-test"}, {"turnId", "stopped"}};
    const auto wire = QString::fromUtf8(json(Object{{"type", "command"}, {"command", cmd}}));
    for (int delivery = 1; delivery <= 2; ++delivery) {
      peer->sendTextMessage(wire);
      QVERIFY(waitFor([&] { return !agent->commandQueue.isEmpty() || agent->paused; }, 3000));
      QVERIFY(!agent->paused);
      QCOMPARE(agent->relay->state(), QAbstractSocket::ConnectedState);
      QCOMPARE(agent->commandQueue.size(), 1);
      agent->tick();
      QVERIFY(waitFor([&] {
        return std::count_if(received.begin(), received.end(), [&](const Object &message) {
          return message["type"] == "command.result" &&
                 message["result"].toObject()["commandId"] == cmd["commandId"];
        }) == delivery;
      }, 3000));
      const auto result = std::find_if(received.crbegin(), received.crend(), [&](const Object &message) {
        return message["type"] == "command.result" &&
               message["result"].toObject()["commandId"] == cmd["commandId"];
      })->value("result").toObject();
      QCOMPARE(result["status"], QJsonValue("succeeded"));
      QCOMPARE(result["result"].toObject()["turnId"],
               QJsonValue(onDesktop ? "desktop-turn" : "turn-new"));
      QVERIFY(!agent->paused);
      QCOMPARE(agent->relay->state(), QAbstractSocket::ConnectedState);
    }
    QList<Object> requests;
    if (onDesktop) {
      requests = desktopFixture->requests;
    } else {
      for (const auto &line : read(temp.path() + "/requests.jsonl").split('\n'))
        if (!line.isEmpty())
          requests.append(parse(line).toObject());
    }
    int starts = 0;
    for (const auto &request : requests) {
      if (request["method"] != (onDesktop ? "thread-follower-start-turn" : "turn/start"))
        continue;
      ++starts;
      const auto params = request["params"].toObject();
      QCOMPARE(onDesktop ? params["turnStart"].toObject()["request"].toObject()["input"]
                         : params["input"], QJsonValue(Array{}));
    }
    QCOMPARE(starts, 1);
    agent->pause();
  }

  void createAtCapacityKeepsOrderedBoundedWireState() {
    agent->refreshCatalog();
    fillPreviews();
    QWebSocketServer server("Synthetic", QWebSocketServer::NonSecureMode);
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    QList<Object> received;
    connect(&server,&QWebSocketServer::newConnection,&server,[&] {
      auto peer=server.nextPendingConnection();
      connect(peer,&QWebSocket::textMessageReceived,&server,[&](QString text) {
        received.append(parse(text.toUtf8()).toObject());
      });
    });
    agent->credentials["relayUrl"]="http://127.0.0.1:"+QString::number(server.serverPort());
    agent->connectRelay();
    QVERIFY(waitFor([&]{return !received.isEmpty();},3000));
    auto cmd=command("thread.create");
    cmd["payload"]=Object{{"type","thread.create"},{"projectId","project-test"}};
    agent->processCommand(cmd);
    QVERIFY(waitFor([&]{return received.last()["type"]=="command.result";},3000));
    QCOMPARE(received.last()["result"].toObject()["status"],QJsonValue("succeeded"));
    auto state=received.first()["snapshot"].toObject();
    auto threads=state["threads"].toObject();
    qint64 sequence=state["lastSeq"].toInteger();
    QStringList changes;
    for (const auto &message:received) {
      if(message["type"]!="device.event") continue;
      auto event=message["event"].toObject(),change=event["change"].toObject();
      QCOMPARE(event["seq"].toInteger(),++sequence);
      const auto type=change["type"].toString(); changes.append(type);
      if(type=="thread.removed") threads.remove(change["threadId"].toString());
      if(type=="thread.updated") {auto t=change["thread"].toObject();threads[t["id"].toString()]=t;}
      QVERIFY(threads.size()<=DefaultSyncedThreads);
    }
    QCOMPARE(changes,QStringList({"thread.removed","thread.updated"}));
    QVERIFY(!threads.contains("preview-00"));
    QVERIFY(threads.contains("created-thread-1"));
    QVERIFY(!agent->rawThreads.contains("preview-00"));
    QVERIFY(!agent->dirtyThreads.contains("preview-00"));
    bool inCatalog=false;
    for(const auto &t:agent->catalog["threads"].toArray()) inCatalog|=t.toObject()["id"]=="preview-00";
    QVERIFY(inCatalog);
    QVERIFY(!agent->paused);
    QCOMPARE(agent->relay->state(),QAbstractSocket::ConnectedState);
    const auto requests=read(temp.path()+"/requests.jsonl");
    agent->processCommand(cmd);
    QCOMPARE(read(temp.path()+"/requests.jsonl"),requests);
    QVERIFY(!requests.contains("thread/delete"));
    agent->pause();
  }
  void protectedPreviewsAreNotEvicted_data() {
    QTest::addColumn<QString>("protection");
    for(const auto &value:QStringList{"active","active-id","request","pending-request","subagent","queue","stored-queue","owned","new","awaiting"})
      QTest::newRow(qPrintable(value))<<value;
  }
  void protectedPreviewsAreNotEvicted() {
    QFETCH(QString,protection);
    fillPreviews();
    auto threads=agent->snapshot["threads"].toObject(), t=threads["preview-00"].toObject();
    if(protection=="active") t["status"]="active";
    if(protection=="active-id") t["activeTurnId"]="turn";
    if(protection=="request") t["requests"]=Array{Object{{"id","approval"}}};
    if(protection=="pending-request") agent->pendingRequests["request"]={{"params",Object{{"threadId","preview-00"}}}};
    if(protection=="subagent") t["subAgents"]=Array{Object{{"status","running"}}};
    if(protection=="queue") t["queuedMessages"]=Array{Object{{"id","queued"}}};
    if(protection=="stored-queue") sql(agent->journal,"INSERT INTO queued_messages(id,thread_id,text,images,created_at,status) VALUES('pending','preview-00','prompt','[]',1,'queued')");
    if(protection=="owned") agent->owned.insert("preview-00");
    if(protection=="new") agent->newThreads.insert("preview-00");
    if(protection=="awaiting") agent->awaitingQueue.insert("preview-00");
    threads["preview-00"]=t;agent->snapshot["threads"]=threads;
    auto source=raw();source["id"]="extra";
    agent->commit({{"type","thread.updated"},{"thread",normalizeThread(source,0)}});
    threads=agent->snapshot["threads"].toObject();
    QVERIFY(threads.contains("preview-00"));
    QVERIFY(!threads.contains("preview-01"));
    QVERIFY(threads.contains("extra"));
    QCOMPARE(threads.size(),DefaultSyncedThreads);
  }
  void allProtectedRefusesBeforeCreatingAndKeepsExistingUpdates() {
    agent->refreshCatalog();fillPreviews();
    for(const auto &id:agent->snapshot["threads"].toObject().keys()) agent->owned.insert(id);
    const auto before=agent->snapshot;
    auto cmd=command("thread.create");cmd["payload"]=Object{{"type","thread.create"},{"projectId","project-test"}};
    agent->processCommand(cmd);
    QCOMPARE(agent->snapshot,before);
    QVERIFY(!read(temp.path()+"/requests.jsonl").contains("thread/start"));
    auto q=sql(agent->journal,"SELECT result FROM native_commands");QVERIFY(q.next());
    auto result=parse(q.value(0).toByteArray()).toObject();
    QCOMPARE(result["status"],QJsonValue("failed"));QCOMPARE(result["code"],QJsonValue("thread-limit"));
    auto source=raw();source["id"]="extra";
    QVERIFY_EXCEPTION_THROWN(agent->commit({{"type","thread.updated"},{"thread",normalizeThread(source,0)}}),Error);
    QCOMPARE(agent->snapshot,before);
    auto existing=before["threads"].toObject()["preview-00"].toObject();existing["title"]="changed";
    agent->commit({{"type","thread.updated"},{"thread",existing}});
    QCOMPARE(agent->snapshot["lastSeq"].toInteger(),before["lastSeq"].toInteger()+1);
    QVERIFY(!agent->paused);
  }
  void liveThreadLimitChangesKeepProtectedTasks() {
    fillPreviews();
    agent->relayMessage({{"type","device.settings"},{"threadLimit",30}});
    QCOMPARE(agent->threadLimit,30);
    for(int i=0;i<10;++i) {auto source=raw();source["id"]="extra-"+QString::number(i);agent->commit({{"type","thread.updated"},{"thread",normalizeThread(source,0)}});}
    QCOMPARE(agent->snapshot["threads"].toObject().size(),30);
    agent->owned.insert("preview-00");agent->owned.insert("preview-01");
    agent->relayMessage({{"type","device.settings"},{"threadLimit",1}});
    QCOMPARE(agent->snapshot["threads"].toObject().size(),2);
    QVERIFY_EXCEPTION_THROWN(agent->ensureThreadSlot(),Error);
    agent->owned.remove("preview-01");
    QVERIFY(agent->trimThreadPreviews(agent->threadLimit));
    QCOMPARE(agent->snapshot["threads"].toObject().size(),1);
    QVERIFY(agent->snapshot["threads"].toObject().contains("preview-00"));
    for(const auto &bad:Array{0,31,1.5,"30",QJsonValue::Null}) QVERIFY_EXCEPTION_THROWN(agent->applyThreadLimit(bad),Error);
    QCOMPARE(agent->threadLimit,1);
  }

  void settingsRejectionDoesNotChangeLocalPolicy() {
    setFixture({{"rejectSettings", true}});
    agent->refreshCatalog();
    agent->watch("thread-test");
    const auto before = agent->effectiveSettings["thread-test"];
    auto cmd = command("thread.effort.update");
    auto p = cmd["payload"].toObject();
    p["expectedModel"] = "synthetic-model";
    p["expectedEffort"] = "medium";
    p["effort"] = "high";
    cmd["payload"] = p;
    QVERIFY_EXCEPTION_THROWN(agent->execute(cmd), Error);
    QCOMPARE(agent->effectiveSettings["thread-test"]["effort"],
             before["effort"]);
  }
  void activeSettingsDoNotResumeOrInterruptTheWriter() {
    agent->refreshCatalog();
    agent->watch("thread-test");
    agent->resume("thread-test");
    auto threads = agent->snapshot["threads"].toObject();
    auto thread = threads["thread-test"].toObject();
    thread["status"] = "active";
    thread["activeTurnId"] = "turn";
    threads["thread-test"] = thread;
    agent->snapshot["threads"] = threads;
    const auto before = read(temp.path() + "/requests.jsonl");
    auto cmd = command("thread.effort.update");
    cmd["payload"] = Object{{"type", "thread.effort.update"},
                            {"threadId", "thread-test"},
                            {"expectedModel", "synthetic-model"},
                            {"expectedEffort", "medium"}, {"effort", "high"}};
    QVERIFY(agent->executeTurn(cmd, {}, false)["acknowledgedByAppServer"].toBool());
    auto p = Object{{"type", "thread.permissions.update"},
                    {"threadId", "thread-test"}, {"mode", "read-only"},
                    {"expectedPermissions", permissionSettings(agent->effectiveSettings["thread-test"])["fingerprint"]}};
    cmd["payload"] = p;
    QVERIFY(agent->executeTurn(cmd, {}, false)["acknowledgedByAppServer"].toBool());
    const auto added = read(temp.path() + "/requests.jsonl").mid(before.size());
    QVERIFY(added.contains("thread/settings/update"));
    QVERIFY(!added.contains("thread/resume"));
    QVERIFY(!added.contains("turn/interrupt"));
    agent->owned.remove("thread-test");
    QVERIFY_EXCEPTION_THROWN(agent->executeTurn(cmd, {}, false), Error);
    QCOMPARE(read(temp.path() + "/requests.jsonl").mid(before.size()), added);
  }
  void continueInterruptedTurnWithNoUserText() {
    setFixture({{"turns", Array{Object{{"id", "stopped"},
                                      {"status", "interrupted"}, {"items", Array{}}}}}});
    agent->refreshCatalog();
    agent->watch("thread-test");
    auto cmd = command("turn.continue");
    cmd["payload"] = Object{{"type", "turn.continue"},
                            {"threadId", "thread-test"}, {"turnId", "stopped"}};
    QCOMPARE(agent->execute(cmd)["turnId"], QJsonValue("turn-new"));
    int starts = 0;
    for (const auto &line : read(temp.path() + "/requests.jsonl").split('\n')) {
      if (line.isEmpty()) continue;
      const auto req = parse(line).toObject();
      if (req["method"] != "turn/start") continue;
      ++starts;
      QCOMPARE(req["params"].toObject()["input"].toArray(), Array{});
    }
    QCOMPARE(starts, 1);
    auto payload = cmd["payload"].toObject();
    payload["turnId"] = "different-turn";
    cmd["payload"] = payload;
    const auto before = read(temp.path() + "/requests.jsonl");
    QVERIFY_EXCEPTION_THROWN(agent->executeTurn(cmd, {}, false), Error);
    QCOMPARE(read(temp.path() + "/requests.jsonl"), before);
  }
  void permissionsRequireActualConfirmation() {
    agent->refreshCatalog();
    agent->watch("thread-test");
    auto cmd = command("thread.permissions.update");
    auto p = cmd["payload"].toObject();
    p["mode"] = "full-access";
    p["expectedPermissions"] = permissionSettings(
        agent->effectiveSettings["thread-test"])["fingerprint"];
    cmd["payload"] = p;
    auto result = agent->execute(cmd);
    QCOMPARE(result["permissions"].toObject()["mode"],
             QJsonValue("full-access"));
    agent->watch("thread-test");
    p["mode"] = "read-only";
    p["expectedPermissions"] = permissionSettings(
        agent->effectiveSettings["thread-test"])["fingerprint"];
    cmd["payload"] = p;
    auto resume = fixtureState()["resume"].toObject();
    resume["sandbox"] = Object{{"type", "dangerFullAccess"}};
    resume["approvalPolicy"] = "never";
    setFixture({{"omitSettingsAck", true}, {"resume", resume}});
    try {
      agent->execute(cmd);
      QFAIL("unconfirmed permissions must not succeed");
    } catch (const Error &e) {
      QCOMPARE(e.code, QString("permissions-update-unconfirmed"));
      QVERIFY(e.uncertain);
    }
    QCOMPARE(
        permissionSettings(agent->effectiveSettings["thread-test"])["mode"],
        QJsonValue("full-access"));
  }
  void rejectsResumeWithMissingWritableRoot() {
    auto state = fixtureState();
    auto response = state["resume"].toObject();
    response["sandbox"] =
        Object{{"type", "workspaceWrite"},
               {"writableRoots", Array{temp.path() + "/different"}}};
    setFixture({{"resume", response}});
    agent->refreshCatalog();
    QVERIFY_EXCEPTION_THROWN(agent->execute(command()), Error);
    QVERIFY(!read(temp.path() + "/requests.jsonl").contains("turn/start"));
  }
  void requestApprovalAndDuplicateResponse() {
    agent->refreshCatalog();
    agent->watch("thread-test");
    Object request{
        {"id", 42},
        {"method", "item/commandExecution/requestApproval"},
        {"params", Object{{"threadId", "thread-test"},
                          {"turnId", "turn"},
                          {"availableDecisions", Array{"accept", "decline"}}}}};
    agent->pendingRequests["42"] = request;
    auto rawThread = raw();
    rawThread["threadRuntimeStatus"] = Object{{"type", "active"}};
    rawThread["turns"] = Array{
        Object{{"id", "turn"}, {"status", "inProgress"}, {"items", Array{}}}};
    rawThread["requests"] = Array{request};
    agent->rawThreads["thread-test"] = rawThread;
    agent->updateThread("thread-test");
    auto cmd = command("approval.respond");
    cmd["payload"] = Object{{"type", "approval.respond"},
                            {"threadId", "thread-test"},
                            {"turnId", "turn"},
                            {"requestId", "42"},
                            {"decision", "accept"}};
    QVERIFY(
        agent->executeTurn(cmd, {}, false)["acknowledgedByAppServer"].toBool());
    agent->pendingRequests["42"] = request;
    QVERIFY_EXCEPTION_THROWN(agent->executeTurn(cmd, {}, false), Error);
  }
  void timingJoinedByItemId() {
    setFixture({{"itemEntries", Array{Object{{"turnId", "turn"},
                                             {"item", Object{{"id", "b"}}},
                                             {"startedAtMs", 200},
                                             {"completedAtMs", 300}},
                                      Object{{"turnId", "turn"},
                                             {"item", Object{{"id", "a"}}},
                                             {"startedAtMs", 100},
                                             {"completedAtMs", 150}}}}});
    agent->ensureRpc();
    auto turn = agent->timedTurn(
        "thread-test",
        {{"id", "turn"},
         {"items", Array{Object{{"id", "a"}}, Object{{"id", "b"}}}}},
        true);
    QCOMPARE(
        turn["itemTimingsById"].toObject()["a"].toObject()["completedAtMs"],
        QJsonValue(150));
  }
  void historyPagesEveryItemInLongTurnsAndRejectsCrossThreadCursors() {
    Array items;
    for (int i = 0; i < 179; ++i) items.append(Object{{"id", "item-" + QString::number(i)},
      {"type", i == 1 ? "subAgentActivity" : i == 2 ? "imageView" : i == 3 ? "contextCompaction" : "commandExecution"}});
    auto changed = Object{{"id", "edit"}, {"type", "fileChange"}, {"status", "completed"},
      {"changes", Array{Object{{"path", "/synthetic/test.ts"}, {"kind", Object{{"type", "update"}}}, {"diff", "--- a\n+++ b\n@@ -1 +1,2 @@\n-old\n+new\n+second\n"}}}}};
    items.append(changed);
    setFixture({{"turns", Array{Object{{"id", "long"}, {"status", "completed"}, {"items", items}},
      Object{{"id", "older"}, {"status", "completed"}, {"items", Array{}}}}}});
    const auto first = agent->history("thread-test", QJsonValue::Null);
    QJsonValue cursor = first["nextCursor"];
    QVERIFY(cursor.toString().startsWith("codexer-items-v1:"));
    QCOMPARE(first["turns"].toArray().size(), 1);
    auto recent = first["turns"].toArray()[0].toObject();
    QVERIFY(recent["itemsTruncatedBefore"].toBool());
    QVERIFY(!recent["itemsTruncatedAfter"].toBool());
    QCOMPARE(recent["items"].toArray().last().toObject()["fileOperations"].toArray()[0].toObject()["additions"], QJsonValue(2));
    QCOMPARE(recent["items"].toArray().last().toObject()["fileOperations"].toArray()[0].toObject()["deletions"], QJsonValue(1));
    QVERIFY_EXCEPTION_THROWN(agent->history("another-thread", cursor), Error);
    Array all = recent["items"].toArray();
    int pages = 1;
    while (cursor.isString()) {
      auto page = agent->history("thread-test", cursor);
      auto turn = page["turns"].toArray()[0].toObject();
      QVERIFY(turn["itemsTruncatedAfter"].toBool());
      Array combined = turn["items"].toArray(); for (const auto &v : all) combined.append(v); all = combined;
      cursor = page["nextCursor"]; QVERIFY(++pages <= 3);
      if (!cursor.isString()) QVERIFY(!page["turns"].toArray().last().toObject().contains("fileChanges"));
    }
    QCOMPARE(all.size(), items.size());
    for (int i = 0; i < all.size(); ++i) QCOMPARE(all[i].toObject()["id"], items[i].toObject()["id"]);
    QCOMPARE(all[3].toObject()["type"], QJsonValue("contextCompaction"));
    // The first page can be reconstructed after restarting the Agent; cursors
    // contain item identity and thread scope rather than an in-memory offset.
    auto again = agent->history("thread-test", QJsonValue::Null);
    QCOMPARE(again["nextCursor"], first["nextCursor"]);
  }
  void legacyCommandsNeverExecuteAgain() {
    auto cmd = command();
    auto key =
        QString::fromUtf8(json(Array{cmd["deviceId"], cmd["commandId"]}));
    sql(agent->journal,
        "INSERT INTO commands(key,hash,state,result) VALUES(?,?,'succeeded',?)",
        {key, "old-json-key-order", json(Object{{"status", "succeeded"}})});
    agent->processCommand(cmd);
    QVERIFY(!agent->rpc);
  }
  void persistentQueueDoesNotResendSendingRows() {
    sql(agent->journal,
        "INSERT INTO "
        "queued_messages(id,thread_id,text,images,attachments,created_at,"
        "status) VALUES('queue','thread-test','hello','[]','[]',1,'sending')");
    auto credentials = agent->credentials;
    agent->closeAgent();
    agent->credentials = credentials;
    agent->openJournal();
    auto rows = agent->queued("thread-test");
    QCOMPARE(rows.size(), 1);
    QCOMPARE(rows[0].toObject()["status"], QJsonValue("failed"));
  }
  void catalogFollowsDesktopProjectAssignmentsWithoutChangingCwd() {
    QTemporaryDir home;
    QVERIFY(home.isValid());
    agent->settings["codexHome"] = home.path();
    const auto root = home.filePath("original");
    const Array projects{
        Object{{"id", "original"}, {"roots", Array{root}}},
        Object{{"id", "destination"}, {"roots", Array{home.filePath("other")}}}};
    const auto thread = Object{{"id", "thread-test"}, {"cwd", root}};
    setFixture({{"threadList", Array{thread}}, {"projects", projects}});
    const auto entry = [&] {
      agent->refreshCatalog();
      return agent->catalog["threads"].toArray().first().toObject();
    };
    QCOMPARE(entry()["projectId"], QJsonValue("original"));

    const auto path = home.filePath(".codex-global-state.json");
    save(path, json(Object{
        {"thread-project-assignments",
         Object{{"thread-test", Object{{"projectKind", "local"}, {"projectId", "legacy"}}}}},
        {"app-server-project-id-by-legacy-project-id-by-host",
         Object{{"local:" + home.path(), Object{{"legacy", "destination"}}}}}}));
    const auto moved = entry();
    QCOMPARE(moved["projectId"], QJsonValue("destination"));
    QCOMPARE(moved["cwd"], QJsonValue(root));

    auto explicitThread = thread;
    explicitThread["projectId"] = "original";
    setFixture({{"threadList", Array{explicitThread}}, {"projects", projects}});
    QCOMPARE(entry()["projectId"], QJsonValue("original"));
    save(path, json(Object{{"projectless-thread-ids", Array{"thread-test"}}}));
    setFixture({{"threadList", Array{thread}}, {"projects", projects}});
    QVERIFY(entry()["projectId"].isNull());
  }
  void nativeProjectCreateAndDelete() {
    QTemporaryDir projects;
    QVERIFY(projects.isValid());
    agent->settings["projectParents"] = Array{projects.path()};
    setFixture({{"threadList", Array{}}, {"projects", Array{}}});
    agent->refreshCatalog();
    auto parent = agent->catalog["projectCreation"]
                      .toObject()["parents"]
                      .toArray()[0]
                      .toObject().value("id");
    auto cmd = command("project.create");
    cmd["payload"] = Object{{"type", "project.create"},
                            {"parentId", parent},
                            {"name", "Sample"},
                            {"relativePath", "new-project"},
                            {"mode", "new"}};
    auto created = agent->project(cmd);
    QCOMPARE(created["projectId"], QJsonValue("created-project"));
    QVERIFY(QFileInfo(projects.path() + "/new-project").isDir());
    save(projects.path() + "/new-project/owned.txt", "isolated fixture");
    cmd["payload"] = Object{{"type", "project.delete.prepare"},
                            {"projectId", "created-project"}};
    auto plan = agent->project(cmd);
    QVERIFY(plan["directoryDeletion"].toBool());
    cmd["payload"] = Object{{"type", "project.delete"},
                            {"projectId", "created-project"},
                            {"token", plan["token"]},
                            {"deleteDirectory", true}};
    auto deleted = agent->project(cmd);
    QVERIFY(deleted["directoryDeleted"].toBool());
    QVERIFY(!QFileInfo::exists(projects.path() + "/new-project"));
  }
  void projectDeletionRejectsNonemptyAndProtected() {
    agent->refreshCatalog();
    auto cmd = command("project.delete.prepare");
    cmd["payload"] = Object{{"type", "project.delete.prepare"},
                            {"projectId", "project-test"}};
    QVERIFY_EXCEPTION_THROWN(agent->project(cmd), Error);
    setFixture({{"threadList", Array{}}});
    auto plan = agent->project(cmd);
    QVERIFY(!plan["directoryDeletion"].toBool());
    QVERIFY(QFileInfo(temp.path()).isDir());
  }
  void projectDeletionPinsIdentity() {
    QTemporaryDir projects;
    auto path = projects.path() + "/target";
    QDir().mkdir(path);
    setFixture({{"threadList", Array{}},
                {"projects",
                 Array{Object{{"id", "project-test"},
                              {"name", "Target"},
                              {"roots", Array{Object{{"path", path}}}}}}}});
    agent->refreshCatalog();
    auto cmd = command("project.delete.prepare");
    cmd["payload"] = Object{{"type", "project.delete.prepare"},
                            {"projectId", "project-test"}};
    auto plan = agent->project(cmd);
    QVERIFY(plan["directoryDeletion"].toBool());
    QVERIFY(QDir().rename(path, path + "-original"));
    QVERIFY(QDir().mkdir(path));
    save(path + "/keep.txt", "must survive");
    cmd["payload"] = Object{{"type", "project.delete"},
                            {"projectId", "project-test"},
                            {"token", plan["token"]},
                            {"deleteDirectory", true}};
    QVERIFY_EXCEPTION_THROWN(agent->project(cmd), Error);
    QVERIFY(QFileInfo::exists(path + "/keep.txt"));
  }
  void updateDownloadUsesReleaseIdAndVerifiesHash() {
    QTcpServer server;
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    QByteArray package = "synthetic installer bytes";
    auto releaseId = uuid();
    const auto target = platform() == "win32" ? "agent-windows-x64-setup"
                        : QSysInfo::currentCpuArchitecture() == "arm64" ? "agent-macos-arm64"
                                                                       : "agent-macos-x64";
    QStringList paths;
    Object release{{"id", releaseId},
                   {"target", target},
                   {"name", platform() == "win32" ? "Sample.exe" : "Sample.dmg"},
                   {"version", "99.0.0"},
                   {"buildNumber", 1},
                   {"notes", ""},
                   {"size", package.size()},
                   {"sha256", hash(package)},
                   {"uploadedAt", double(now())}};
    connect(&server, &QTcpServer::newConnection, &server, [&] {
      auto peer = server.nextPendingConnection();
      auto buffer = std::make_shared<QByteArray>();
      connect(peer, &QTcpSocket::readyRead, peer, [&, peer, buffer] {
        buffer->append(peer->readAll());
        if (!buffer->contains("\r\n\r\n"))
          return;
        auto path = QString::fromUtf8(buffer->split(' ')[1]);
        paths << path;
        auto body = path.endsWith("/download")
                        ? package
                        : json(Object{{"release", release}});
        peer->write("HTTP/1.1 200 OK\r\nContent-Length: " +
                    QByteArray::number(body.size()) +
                    "\r\nConnection: close\r\n\r\n" + body);
        peer->disconnectFromHost();
      });
      connect(peer, &QTcpSocket::disconnected, peer, &QObject::deleteLater);
    });
    agent->credentials["relayUrl"] =
        "http://127.0.0.1:" + QString::number(server.serverPort());
    agent->checkUpdate();
    QVERIFY(agent->updateState["available"].toBool());
    agent->downloadUpdate();
    QVERIFY(waitFor([&] { return !agent->download; }, 5000));
    QVERIFY(agent->updateState["downloaded"].toBool());
    QCOMPARE(read(agent->downloadedPath), package);
    QVERIFY(paths.contains("/v1/client-releases/" + QString(target) + '/' +
                           releaseId + "/download"));
    release["sha256"] = QString(64, '0');
    agent->checkUpdate();
    agent->downloadUpdate();
    QVERIFY(waitFor([&] { return !agent->download; }, 5000));
    QVERIFY(!agent->updateState["downloaded"].toBool());
  }

  void desktopUsageCollectedBeforeDisplayBatching() {
    const auto initial = usageState("old", false, counts(1000, 100, 500));
    DesktopFixture fixture(initial);
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "auto";
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QVERIFY(waitFor([&] { return agent->desktop->watched["thread-test"].compatible; }, 1000));
    agent->watch("thread-test"); // Initial snapshot arrived before watch membership.
    const auto seq = agent->snapshot["lastSeq"].toInteger();
    auto change = [](Array path, QJsonValue value) {
      return Object{{"op", "replace"}, {"path", path}, {"value", value}};
    };
    fixture.patch({change({"threadRuntimeStatus", "type"}, "active"),
        change({"turns"}, usageState("new", true, {})["turns"])}, 0, 1);
    fixture.patch({change({"latestTokenUsageInfo"}, Object{{"total", counts(1500, 130, 900)},
        {"last", counts(500, 30, 400)}})}, 1, 2);
    fixture.patch({change({"latestTokenUsageInfo"}, Object{{"total", counts(1900, 150, 1200)},
        {"last", counts(400, 20, 300)}})}, 2, 3);
    fixture.patch({change({"threadRuntimeStatus", "type"}, "idle"),
        change({"turns"}, usageState("new", false, {})["turns"])}, 3, 4);
    QVERIFY(waitFor([&] { return agent->desktop->watched["thread-test"].revision == 4; }, 1000));
    // No display update/timer has run; every raw IPC patch was observed.
    QCOMPARE(agent->snapshot["lastSeq"].toInteger(), seq);
    const auto saved = agent->usageRecord("thread-test", "new");
    QCOMPARE(saved["inputTokens"], QJsonValue(900));
    QCOMPARE(saved["outputTokens"], QJsonValue(50));
    QCOMPARE(saved["cachedInputTokens"], QJsonValue(700));
    QCOMPARE(saved["state"], QJsonValue("complete"));
    QCOMPARE(saved["model"], QJsonValue("model-a"));
    QVERIFY(agent->usageRecord("thread-test", "old").isEmpty());
    agent->updateThread("thread-test");
    const auto live = agent->snapshot["threads"].toObject()["thread-test"].toObject();
    QCOMPARE(live["turns"].toArray().last().toObject()["tokenUsage"], QJsonValue(saved));
    setFixture({{"turns", Array{Object{{"id", "new"}, {"status", "completed"}, {"items", Array{}}}}}});
    QCOMPARE(agent->history("thread-test", QJsonValue::Null)["turns"].toArray()[0].toObject()["tokenUsage"], QJsonValue(saved));
    fixture.snapshot();
    QVERIFY(waitFor([&] { return agent->desktop->watched["thread-test"].revision == 0; }, 1000));
    QCOMPARE(agent->usageRecord("thread-test", "new"), saved);
  }
  void desktopUsageTemporaryIdentityAndCanonicalHistory() {
    desktopUsage(usageState("old", false, counts(1000, 100, 500)));
    auto temporary = usageState("", true, counts(1000, 100, 500));
    desktopUsage(temporary);
    desktopUsage(usageState("new", true, counts(1000, 100, 500)));
    auto canonical = usageState("new", false, counts(1500, 130, 900));
    const auto turns = canonical.take("turns").toArray();
    canonical["turnHistory"] = Object{{"kind", "canonical"}, {"history", Object{
        {"entitiesByKey", Object{{"a", turns[0]}, {"b", turns[1]}}},
        {"islands", Array{Object{{"entries", Array{Object{{"value", "a"}}, Object{{"value", "b"}}}}}}}}}};
    desktopUsage(canonical);
    const auto saved = agent->usageRecord("thread-test", "new");
    QCOMPARE(saved["inputTokens"], QJsonValue(500));
    QCOMPARE(saved["state"], QJsonValue("complete"));
    QVERIFY(agent->usageRecord("thread-test", "unknown").isEmpty());
  }
  void desktopUsageMidTurnAndConnectionGap() {
    desktopUsage(usageState("new", true, counts(1500, 130, 900)));
    QVERIFY(agent->usageRecord("thread-test", "new").isEmpty());
    desktopUsage(usageState("new", true, counts(1900, 150, 1200)));
    agent->desktop->watched["thread-test"].compatible = false;
    emit agent->desktop->threadChanged("thread-test");
    QVERIFY(!agent->usageObservations.contains("thread-test"));
    desktopUsage(usageState("new", true, counts(2500, 180, 1600)));
    desktopUsage(usageState("new", false, counts(2700, 190, 1700)));
    const auto saved = agent->usageRecord("thread-test", "new");
    QCOMPARE(saved["inputTokens"], QJsonValue(600));
    QCOMPARE(saved["outputTokens"], QJsonValue(30));
    QCOMPARE(saved["state"], QJsonValue("partial"));
  }
  void desktopUsageSkippedTurnsAndCounterReset() {
    desktopUsage(usageState("old", false, counts(1000, 100, 500)));
    desktopUsage(usageState("new", true, counts(1900, 150, 1200), "skipped"));
    QVERIFY(agent->usageRecord("thread-test", "new").isEmpty());
    desktopUsage(usageState("new", true, counts(2000, 160, 1250), "skipped"));
    desktopUsage(usageState("new", true, counts(100, 10, 50), "skipped"));
    desktopUsage(usageState("new", false, counts(200, 20, 100), "skipped"));
    const auto saved = agent->usageRecord("thread-test", "new");
    QCOMPARE(saved["inputTokens"], QJsonValue(200));
    QCOMPARE(saved["outputTokens"], QJsonValue(20));
    QCOMPARE(saved["cachedInputTokens"], QJsonValue(100));
    QCOMPARE(saved["state"], QJsonValue("partial"));
  }
  void notificationUsageTurnIdentityAndDuplicates() {
    agent->ensureRpc();
    auto notify = [&](QString method, Object params) {
      params["threadId"] = "thread-test";
      emit agent->rpc->notification(method, params);
    };
    agent->rawThreads["thread-test"] = usageState("new", true, {});
    notify("turn/started", {{"turn", Object{{"id", "new"}}}});
    const Object first{{"total", counts(1500, 130, 900)}, {"last", counts(500, 30, 400)}};
    notify("thread/tokenUsage/updated", {{"turnId", "new"}, {"tokenUsage", first}});
    notify("turn/started", {{"turn", Object{{"id", "new"}}}}); // Duplicate start.
    notify("thread/tokenUsage/updated", {{"turnId", "new"}, {"tokenUsage", first}});
    notify("thread/tokenUsage/updated", {{"turnId", "other"}, {"tokenUsage", Object{{"total", counts(1600, 140, 950)}}}});
    notify("thread/tokenUsage/updated", {{"turnId", "new"}, {"tokenUsage", Object{{"total", counts(1900, 150, 1200)}}}});
    notify("turn/completed", {{"turn", Object{{"id", "other"}}}});
    QCOMPARE(agent->usageRecord("thread-test", "new")["state"], QJsonValue("running"));
    notify("turn/completed", {{"turn", Object{{"id", "new"}}}});
    const auto saved = agent->usageRecord("thread-test", "new");
    QCOMPARE(saved["inputTokens"], QJsonValue(900));
    QCOMPARE(saved["outputTokens"], QJsonValue(50));
    QCOMPARE(saved["state"], QJsonValue("complete"));
    notify("thread/tokenUsage/updated", {{"turnId", "new"}, {"tokenUsage", Object{{"total", counts(1900, 150, 1200)}}}});
    QCOMPARE(agent->usageRecord("thread-test", "new"), saved);
    QVERIFY(agent->usageRecord("thread-test", "other").isEmpty());
  }
  void subAgentUsageCountsDeltasByModelAndIgnoresInheritedHistory() {
    QTemporaryDir home;
    QDir().mkpath(home.filePath("sessions"));
    const auto path = home.filePath("sessions/child.jsonl");
    auto line = [](const QString &type, const Object &payload, int ordinal) {
      return json(Object{{"type", type}, {"payload", payload}, {"ordinal", ordinal}}) + '\n';
    };
    auto tokens = [&](int input, int output, int cached, int ordinal) {
      return line("event_msg", {{"type", "token_count"},
          {"info", Object{{"total_token_usage", Object{{"total_tokens", input + output},
             {"input_tokens", input}, {"output_tokens", output}, {"cached_input_tokens", cached}}}}}}, ordinal);
    };
    auto body = line("session_meta", {{"id", "child"}, {"parent_thread_id", "parent"},
        {"subagent_history_start_ordinal", 10}}, 0) +
        line("turn_context", {{"model", "inherited-model"}}, 1) + tokens(9000, 1000, 0, 2) +
        line("turn_context", {{"model", "gpt-5.3-codex"}}, 10) + tokens(1000, 200, 500, 12) +
        tokens(1000, 200, 500, 13) + // Repeated cumulative notification.
        line("turn_context", {{"model", "gpt-5.4"}}, 14) + tokens(1800, 300, 900, 15);
    save(path, body);
    SubAgentUsageReader reader;
    qint64 budget = 4 * 1024 * 1024;
    auto usage = reader.readUsage(home.path(), "child", "parent", path, 2100, budget);
    QCOMPARE(usage["totalTokens"], QJsonValue(2100));
    QCOMPARE(usage["recordedTokens"], QJsonValue(2100));
    QCOMPARE(usage["partial"], QJsonValue(false));
    const auto models = usage["models"].toArray();
    QCOMPARE(models.size(), 2);
    QCOMPARE(models[0].toObject()["totalTokens"], QJsonValue(1200));
    QCOMPARE(models[1].toObject()["inputTokens"], QJsonValue(800));
    QCOMPARE(models[1].toObject()["cachedInputTokens"], QJsonValue(400));
    QCOMPARE(reader.readUsage(home.path(), "child", "parent", path, 2100, budget), usage);
    auto missing = reader.readUsage(home.path(), "child", "parent", path, 2500, budget);
    QCOMPARE(missing["totalTokens"], QJsonValue(2500));
    QCOMPARE(missing["partial"], QJsonValue(true));
    // Appending an unfinished final line must not lose or count it early.
    auto next = tokens(2000, 350, 1000, 16);
    save(path, body + next.left(next.size() - 1));
    QCOMPARE(reader.readUsage(home.path(), "child", "parent", path, -1, budget)["recordedTokens"], QJsonValue(2100));
    save(path, body + next);
    usage = reader.readUsage(home.path(), "child", "parent", path, -1, budget);
    QCOMPARE(usage["recordedTokens"], QJsonValue(2350));
    QCOMPARE(usage["totalKnown"], QJsonValue(true));
    QCOMPARE(read(path), body + next);
    const auto explicitUsage = line("token_usage_record", {{"thread_id", "child"},
        {"thread_token_usage", Object{{"total_tokens", 3000}, {"input_tokens", 2600},
          {"output_tokens", 400}, {"cached_input_tokens", 1500}}}}, 17);
    const auto otherThread = line("token_usage_record", {{"thread_id", "parent"},
        {"thread_token_usage", Object{{"total_tokens", 90000}, {"input_tokens", 80000},
          {"output_tokens", 10000}, {"cached_input_tokens", 0}}}}, 18);
    save(path, body + next + explicitUsage + otherThread + tokens(80000, 10000, 0, 19));
    usage = reader.readUsage(home.path(), "child", "parent", path, -1, budget);
    QCOMPARE(usage["totalTokens"], QJsonValue(3000));
    QCOMPARE(usage["recordedTokens"], QJsonValue(3000));
    QCOMPARE(usage["partial"], QJsonValue(false));
  }
  void subAgentUsageIsBoundedAndRejectsWrongChildAndEscapedPaths() {
    QTemporaryDir home;
    QDir().mkpath(home.filePath("archived_sessions"));
    const auto path = home.filePath("archived_sessions/child.jsonl");
    const auto meta = json(Object{{"type", "session_meta"},
        {"payload", Object{{"id", "child"}, {"parent_thread_id", "parent"}}}}) + '\n';
    QByteArray padding;
    for (int i = 0; i < 12000; ++i)
      padding += "{\"type\":\"response_item\",\"payload\":{\"type\":\"encrypted\"}}\n";
    const auto token = json(Object{{"type", "event_msg"}, {"payload", Object{{"type", "token_count"},
        {"info", Object{{"total_token_usage", Object{{"total_tokens", 1200}, {"input_tokens", 1000},
          {"cached_input_tokens", 500}, {"output_tokens", 200}}}}}}}}) + '\n';
    save(path, meta + padding + token);
    SubAgentUsageReader reader;
    qint64 budget = 4 * 1024 * 1024;
    auto usage = reader.readUsage(home.path(), "child", "parent", path, 1200, budget);
    QCOMPARE(usage["partial"], QJsonValue(true));
    QCOMPARE(usage["recordedTokens"], QJsonValue(0));
    QVERIFY(budget >= 4 * 1024 * 1024 - 512 * 1024);
    usage = reader.readUsage(home.path(), "child", "parent", path, 1200, budget);
    QCOMPARE(usage["recordedTokens"], QJsonValue(1200));
    QVERIFY(usage["models"].toArray()[0].toObject()["model"].isNull());
    QVERIFY(reader.readUsage(home.path(), "child", "wrong-parent", path, 1200, budget).isEmpty());
    // A path outside sessions can provide only the trusted index total.
    const auto outside = home.filePath("outside.jsonl");
    save(outside, meta + token);
    usage = reader.readUsage(home.path(), "child", "parent", outside, 1200, budget);
    QCOMPARE(usage["recordedTokens"], QJsonValue(0));
    QCOMPARE(usage["partial"], QJsonValue(true));
    // Rotation/truncation invalidates previously attributed models and totals.
    save(path, meta);
    usage = reader.readUsage(home.path(), "child", "parent", path, 0, budget);
    QCOMPARE(usage["totalTokens"], QJsonValue(0));
    QCOMPARE(usage["models"].toArray().size(), 0);
  }
  void subAgentUsageDiscoversNestedClosedChildrenWithoutTakingWriter() {
    QTemporaryDir home;
    agent->settings["codexHome"] = home.path();
    const auto index = home.filePath("state_5.sqlite");
    const auto connection = uuid();
    {
      auto db = QSqlDatabase::addDatabase("QSQLITE", connection);
      db.setDatabaseName(index);
      QVERIFY(db.open());
      sql(db, "CREATE TABLE threads(id TEXT PRIMARY KEY,source TEXT,rollout_path TEXT,tokens_used INTEGER)");
      sql(db, "INSERT INTO threads VALUES('parent','cli','',100)");
      for (const auto &pair : QList<QPair<QString, QString>>{{"child", "parent"}, {"nested", "child"}, {"unrelated", "other"}}) {
        auto source = Object{{"subagent", Object{{"thread_spawn", Object{{"parent_thread_id", pair.second}, {"agent_nickname", pair.first}}}}}};
        sql(db, "INSERT INTO threads VALUES(?,?,?,?)", {pair.first, json(source), QString{}, 1200});
      }
      db.close();
    }
    QSqlDatabase::removeDatabase(connection);
    const auto before = read(index);
    agent->catalog = {{"projects", Array{Object{{"id", "p"}}}},
        {"threads", Array{Object{{"id", "parent"}, {"projectId", "p"}}}}};
    agent->snapshot["threads"] = Object{{"parent", Object{{"id", "parent"},
        {"subAgents", Array{Object{{"threadId", "child"}, {"parentThreadId", "parent"},
          {"status", "shutdown"}, {"statusSource", "reported"}}}}}}};
    agent->refreshProjectUsage(false);
    const auto thread = agent->snapshot["threads"].toObject()["parent"].toObject();
    QCOMPARE(thread["usage"].toObject()["totalTokens"], QJsonValue(100));
    const auto agents = thread["subAgents"].toArray();
    QCOMPARE(agents.size(), 2);
    QCOMPARE(agents[0].toObject()["status"], QJsonValue("shutdown"));
    for (const auto &v : agents)
      QCOMPARE(v.toObject()["usage"].toObject()["totalTokens"], QJsonValue(1200));
    auto stale = thread;
    stale["subAgents"] = Array{};
    agent->rawThreads["parent"] = {{"_normalized", stale}};
    agent->updateThread("parent");
    QCOMPARE(agent->snapshot["threads"].toObject()["parent"].toObject()["subAgents"], thread["subAgents"]);
    const auto first = agent->snapshot["threads"];
    agent->refreshProjectUsage(false);
    QCOMPARE(agent->snapshot["threads"], first);
    QCOMPARE(read(index), before);
    QVERIFY(!agent->rpc);
  }
  void subAgentUsageMetadataCannotExceedThreadWireLimit() {
    Array agents;
    const auto longText = QString(2000, QChar(0x6d4b));
    for (int i = 0; i < 32; ++i)
      agents.append(Object{{"threadId", QString::number(i)}, {"task", longText},
        {"message", longText}, {"status", "completed"}, {"statusSource", "activity"},
        {"usage", Object{{"totalTokens", 1200}, {"recordedTokens", 0},
          {"totalKnown", true}, {"partial", true}, {"models", Array{}}}}});
    const auto bounded = boundTurns({{"subAgents", agents}, {"turns", Array{}}, {"requests", Array{}}});
    QVERIFY(json(bounded).size() <= 256 * 1024);
    QCOMPARE(bounded["subAgents"].toArray().size(), 32);
    for (const auto &a : bounded["subAgents"].toArray())
      QCOMPARE(a.toObject()["usage"].toObject()["totalTokens"], QJsonValue(1200));
  }
  void projectUsageIncludesArchivedUnloadedAndIsReadOnly() {
    QTemporaryDir index;
    QVERIFY(index.isValid());
    agent->settings["codexHome"] = index.path();
    auto writeIndex = [&](const QString &name, double current) {
      const auto connection = uuid();
      {
        auto db = QSqlDatabase::addDatabase("QSQLITE", connection);
        db.setDatabaseName(index.filePath(name));
        if (!db.open()) throw Error("fixture-index-open");
        sql(db, "CREATE TABLE IF NOT EXISTS threads(id TEXT PRIMARY KEY,tokens_used INTEGER)");
        for (const auto &row : Array{Array{"current", current}, Array{"archived", 4000},
              Array{"other", 700}, Array{"unassigned", 50}, Array{"not-in-catalog", 9999}}) {
          const auto values = row.toArray();
          sql(db, "INSERT OR REPLACE INTO threads VALUES(?,?)",
              {values[0].toVariant(), values[1].toVariant()});
        }
        db.close();
      }
      QSqlDatabase::removeDatabase(connection);
    };
    writeIndex("state_2.sqlite", 1);
    writeIndex("state_10.sqlite", 1000);
    const auto before = read(index.filePath("state_10.sqlite"));
    agent->catalog = {{"projects", Array{Object{{"id", "p"}}, Object{{"id", "q"}}, Object{{"id", "empty"}}}},
        {"threads", Array{Object{{"id", "current"}, {"projectId", "p"}},
          Object{{"id", "archived"}, {"projectId", "p"}, {"archived", true}},
          Object{{"id", "other"}, {"projectId", "q"}},
          Object{{"id", "unassigned"}, {"projectId", QJsonValue::Null}}}}};
    auto record = counts(500, 100, 400);
    record["state"] = "complete";
    record["model"] = "gpt-5.3-codex";
    QVERIFY(agent->saveUsage("current", "a", record));
    record = merged(record, counts(600, 200, 450));
    QVERIFY(agent->saveUsage("current", "a", record)); // Upsert, never add twice.
    record = merged(record, counts(100, 100, 50));
    record["model"] = "gpt-5.4";
    QVERIFY(agent->saveUsage("current", "b", record));
    record = merged(record, counts(80, 20, 30));
    record.remove("model");
    QVERIFY(agent->saveUsage("archived", "c", record));
    QVERIFY(agent->saveUsage("not-in-catalog", "d", record));
    agent->snapshot["threads"] = Object{{"current", Object{{"id", "current"}, {"tokenUsage", Object{{"total", counts(1500, 200, 1000)}}}}}};
    agent->refreshProjectUsage(false);
    auto value = agent->catalog["projects"].toArray()[0].toObject()["usage"].toObject();
    QCOMPARE(value["totalTokens"], QJsonValue(5700));
    QCOMPARE(value["totalThreads"], QJsonValue(2));
    QCOMPARE(value["knownThreads"], QJsonValue(2));
    QCOMPARE(value["recordedTokens"], QJsonValue(1100));
    QCOMPARE(value["models"].toArray().size(), 3);
    QCOMPARE(value["models"].toArray()[0].toObject()["model"], QJsonValue(QJsonValue::Null));
    QCOMPARE(value["models"].toArray()[1].toObject()["inputTokens"], QJsonValue(600));
    const auto currentUsage = agent->snapshot["threads"].toObject()["current"].toObject()["usage"].toObject();
    QCOMPARE(currentUsage["totalTokens"], QJsonValue(1700));
    QCOMPARE(currentUsage["recordedTokens"], QJsonValue(1000));
    QCOMPARE(currentUsage["totalKnown"], QJsonValue(true));
    QCOMPARE(currentUsage["models"].toArray().size(), 2);
    QCOMPARE(currentUsage["models"].toArray()[0].toObject()["inputTokens"], QJsonValue(600));
    QVERIFY(!agent->snapshot["threads"].toObject().contains("archived"));
    agent->rawThreads["current"] = {{"id", "current"}, {"title", "Current"},
        {"threadRuntimeStatus", Object{{"type", "idle"}}}, {"turns", Array{}},
        {"latestTokenUsageInfo", Object{{"total", counts(1500, 200, 1000)}}}};
    agent->updateThread("current");
    QCOMPARE(agent->snapshot["threads"].toObject()["current"].toObject()["usage"].toObject(), currentUsage);
    QCOMPARE(agent->catalog["projects"].toArray()[1].toObject()["usage"].toObject()["totalTokens"], QJsonValue(700));
    QCOMPARE(agent->catalog["projects"].toArray()[2].toObject()["usage"].toObject()["totalTokens"], QJsonValue(0));
    QCOMPARE(agent->catalog["unassignedUsage"].toObject()["totalTokens"], QJsonValue(50));
    QCOMPARE(read(index.filePath("state_10.sqlite")), before);
    const auto first = agent->catalog;
    agent->refreshProjectUsage(false);
    QCOMPARE(agent->catalog, first);
    QVERIFY(!agent->rpc); // No model request or thread ownership acquisition.
    writeIndex("state_10.sqlite", 2000);
    agent->refreshProjectUsage(false);
    QCOMPARE(agent->catalog["projects"].toArray()[0].toObject()["usage"].toObject()["totalTokens"], QJsonValue(6000));
    QCOMPARE(agent->snapshot["threads"].toObject()["current"].toObject()["usage"].toObject()["totalTokens"], QJsonValue(2000));
  }
  void projectUsageFallsBackWithoutPretendingHistoryIsComplete() {
    QTemporaryDir index;
    agent->settings["codexHome"] = index.path();
    agent->catalog = {{"projects", Array{Object{{"id", "p"}}}},
        {"threads", Array{Object{{"id", "live"}, {"projectId", "p"}},
          Object{{"id", "journal-only"}, {"projectId", "p"}},
          Object{{"id", "missing"}, {"projectId", "p"}}}}};
    agent->snapshot["threads"] = Object{{"live", Object{{"id", "live"}, {"tokenUsage", Object{{"total", counts(1000, 100, 500)}}}}}};
    auto record = counts(200, 50, 100);
    record["state"] = "partial";
    QVERIFY(agent->saveUsage("journal-only", "a", record));
    agent->refreshProjectUsage(false);
    const auto value = agent->catalog["projects"].toArray()[0].toObject()["usage"].toObject();
    QCOMPARE(value["totalTokens"], QJsonValue(1350));
    QCOMPARE(value["recordedTokens"], QJsonValue(250));
    QCOMPARE(value["knownThreads"], QJsonValue(1));
    QCOMPARE(value["totalThreads"], QJsonValue(3));
    QCOMPARE(value["partial"], QJsonValue(true));
    QVERIFY(!agent->rpc);
  }
  void usageInvalidCounters_data() {
    QTest::addColumn<QJsonValue>("invalid");
    QTest::newRow("negative") << QJsonValue(-1);
    QTest::newRow("fraction") << QJsonValue(1.5);
    QTest::newRow("unsafe") << QJsonValue(9007199254740992.0);
    QTest::newRow("string") << QJsonValue("100");
    QTest::newRow("missing") << QJsonValue(QJsonValue::Undefined);
  }
  void usageInvalidCounters() {
    QFETCH(QJsonValue, invalid);
    agent->startUsage("thread-test", "new");
    auto total = counts(100, 10, 50);
    if (invalid.isUndefined()) total.remove("inputTokens");
    else total["inputTokens"] = invalid;
    agent->observeUsage("thread-test", "new", {{"total", total}, {"last", total}}, true);
    QVERIFY(agent->usageRecord("thread-test", "new").isEmpty());
    total = counts(100, 10, 101); // Cached input must be a subset.
    agent->observeUsage("thread-test", "new", {{"total", total}, {"last", total}}, true);
    QVERIFY(agent->usageRecord("thread-test", "new").isEmpty());
  }
  void usageInconsistentDeltasArePartial() {
    desktopUsage(usageState("old", false, counts(1000, 100, 500)));
    desktopUsage(usageState("new", true, counts(1000, 100, 600)));
    desktopUsage(usageState("new", false, counts(1500, 130, 900)));
    const auto saved = agent->usageRecord("thread-test", "new");
    QCOMPARE(saved["inputTokens"], QJsonValue(500));
    QCOMPARE(saved["cachedInputTokens"], QJsonValue(300));
    QCOMPARE(saved["state"], QJsonValue("partial"));
  }
  void usagePersistenceAndLegacyRecords() {
    agent->startUsage("thread-test", "done");
    agent->observeUsage("thread-test", "done", {{"total", counts(100, 10, 50)}, {"last", counts(100, 10, 50)}}, true);
    agent->finishUsage("thread-test", "done");
    agent->startUsage("thread-test", "running");
    agent->observeUsage("thread-test", "running", {{"total", counts(300, 30, 100)}}, true);
    const auto done = agent->usageRecord("thread-test", "done");
    agent->closeAgent();
    agent->openJournal();
    QCOMPARE(agent->usageRecord("thread-test", "done"), done);
    QCOMPARE(agent->usageRecord("thread-test", "running")["state"], QJsonValue("partial"));
    desktopUsage(usageState("done", false, counts(100, 10, 50)));
    desktopUsage(usageState("done", false, counts(100, 10, 50)));
    QCOMPARE(agent->usageRecord("thread-test", "done"), done);
    sql(agent->usage, "INSERT INTO turn_usage VALUES(?,?,?)", {"thread-test", "bad", "{bad-json"});
    Object turn{{"id", "bad"}};
    agent->enrichUsage("thread-test", turn);
    QVERIFY(!turn.contains("tokenUsage"));
  }
  void usageStorageFailureKeepsEventProcessingAlive() {
    desktopUsage(usageState("old", false, counts(1000, 100, 500)));
    desktopUsage(usageState("new", true, counts(1000, 100, 500)));
    sql(agent->usage, "DROP TABLE turn_usage");
    desktopUsage(usageState("new", true, counts(1500, 130, 900)));
    QVERIFY(agent->dirtyThreads.contains("thread-test"));
    QVERIFY(!agent->usageObservations.contains("thread-test"));
    agent->ensureRpc();
    agent->startUsage("rpc-thread", "turn");
    emit agent->rpc->notification("turn/completed", {{"threadId", "rpc-thread"},
        {"turn", Object{{"id", "turn"}}}});
    QVERIFY(agent->dirtyThreads.contains("rpc-thread"));
    QCOMPARE(agent->view["logs"].toArray().last().toObject()["code"], QJsonValue("token-usage-observation-failed"));
  }
  void usageEnrichmentRespectsLiveAndHistoryBudgets() {
    agent->startUsage("thread-test", "new", "model-a");
    agent->observeUsage("thread-test", "new", {{"total", counts(100, 10, 50)}, {"last", counts(100, 10, 50)}}, true);
    agent->finishUsage("thread-test", "new");
    auto source = usageState("new", false, counts(100, 10, 50));
    auto turn = source["turns"].toArray().last().toObject();
    Array items;
    for (int i = 0; i < 20; ++i)
      items.append(Object{{"id", QString::number(i)}, {"type", "commandExecution"},
                          {"text", QString(4096, 'x')}, {"aggregatedOutput", QString(8192, 'x')}});
    turn["items"] = items;
    source["turns"] = Array{turn};
    auto normalized = normalizeThread(source, 0);
    auto turns = normalized["turns"].toArray();
    auto padded = turns[0].toObject();
    padded["diff"] = QString(256 * 1024 - json(normalized).size(), 'x');
    turns[0] = padded;
    normalized["turns"] = turns;
    QCOMPARE(json(normalized).size(), 256 * 1024);
    source["_normalized"] = normalized;
    agent->rawThreads["thread-test"] = source;
    agent->updateThread("thread-test");
    const auto live = agent->snapshot["threads"].toObject()["thread-test"].toObject();
    QVERIFY(json(live).size() <= 256 * 1024);
    const auto liveTurn = live["turns"].toArray()[0].toObject();
    QCOMPARE(liveTurn["tokenUsage"].toObject()["state"], QJsonValue("complete"));
    QVERIFY(liveTurn["items"].toArray().size() < 20);
    Array historyTurns;
    for (int t = 0; t < 3; ++t) {
      Array largeItems;
      for (int i = 0; i < 40; ++i)
        largeItems.append(Object{{"id", QString::number(i)}, {"type", "agentMessage"},
            {"text", QString(32000, 'x')}, {"aggregatedOutput", QString(32000, 'x')}});
      historyTurns.append(Object{{"id", t == 0 ? "new" : QString::number(t)},
          {"status", "completed"}, {"items", largeItems}});
    }
    setFixture({{"turns", historyTurns}});
    const auto page = agent->history("thread-test", QJsonValue::Null);
    QVERIFY(json(page).size() <= 6 * 1024 * 1024);
    const auto historyTurn = page["turns"].toArray()[0].toObject();
    QCOMPARE(historyTurn["tokenUsage"].toObject()["state"], QJsonValue("complete"));
    QCOMPARE(historyTurn["items"].toArray().size(), 40);
    QVERIFY(page["nextCursor"].toString().startsWith("codexer-items-v1:"));
    auto next = agent->history("thread-test", page["nextCursor"]);
    QVERIFY(json(next).size() <= 6 * 1024 * 1024);
    QCOMPARE(page["turns"].toArray().size() + next["turns"].toArray().size(), 3);
  }
  void desktopContinueRequiresLatestInterruptedTurn_data() {
    QTest::addColumn<QString>("status");
    QTest::addColumn<QString>("expectedId");
    QTest::newRow("interrupted") << QString("interrupted") << QString("stopped");
    QTest::newRow("completed") << QString("completed") << QString("stopped");
    QTest::newRow("stale") << QString("interrupted") << QString("other");
  }
  void desktopContinueRequiresLatestInterruptedTurn() {
    QFETCH(QString, status);
    QFETCH(QString, expectedId);
    try {
      auto state = raw();
      state["turns"] = Array{Object{{"turnId", "stopped"}, {"status", status},
                                    {"items", Array{}}}};
      DesktopFixture fixture(state);
      qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
      agent->settings["runtime"] = "auto";
      agent->desktop->open(agent->settings);
      QVERIFY(agent->desktop->follow("thread-test"));
      QVERIFY(waitFor([&] { return agent->desktop->watched["thread-test"].compatible; }, 1000));
      agent->refreshCatalog();
      auto cmd = command("turn.continue");
      cmd["payload"] = Object{{"type", "turn.continue"},
                              {"threadId", "thread-test"}, {"turnId", expectedId}};
      const bool valid = status == "interrupted" && expectedId == "stopped";
      if (valid)
        QCOMPARE(agent->execute(cmd)["turnId"], QJsonValue("desktop-turn"));
      else
        QVERIFY_EXCEPTION_THROWN(agent->execute(cmd), Error);
      int starts = 0;
      for (const auto &req : fixture.requests) {
        if (req["method"] != "thread-follower-start-turn") continue;
        ++starts;
        const auto input = req["params"].toObject()["turnStart"].toObject()["request"].toObject().value("input");
        QCOMPARE(input, QJsonValue(Array{}));
      }
      QCOMPARE(starts, valid ? 1 : 0);
    } catch (const Error &error) {
      QFAIL(qPrintable(error.code));
    }
  }
  void desktopSettingsRemainAvailableDuringExecution() {
    auto state = raw();
    state["threadRuntimeStatus"] = Object{{"type", "active"}};
    state["turns"] = Array{Object{{"turnId", "turn"}, {"status", "inProgress"}, {"items", Array{}}}};
    state["latestModel"] = "synthetic-model";
    state["latestReasoningEffort"] = "medium";
    state["latestThreadSettings"] = Object{{"model", "synthetic-model"}, {"effort", "medium"},
        {"approvalPolicy", "on-request"}, {"approvalsReviewer", "user"},
        {"sandboxPolicy", Object{{"type", "readOnly"}}}};
    DesktopFixture fixture(state);
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "auto";
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QVERIFY(waitFor([&] { return agent->desktop->watched["thread-test"].compatible; }, 1000));
    agent->refreshCatalog();
    auto cmd = command("thread.effort.update");
    cmd["payload"] = Object{{"type", "thread.effort.update"},
        {"threadId", "thread-test"}, {"expectedModel", "synthetic-model"},
        {"expectedEffort", "medium"}, {"effort", "high"}};
    QVERIFY(agent->execute(cmd)["acknowledgedByDesktop"].toBool());
    QCOMPARE(agent->snapshot["threads"].toObject()["thread-test"].toObject()["status"], QJsonValue("active"));
    for (const auto &req : fixture.requests) {
      QVERIFY(req["method"] != "thread-follower-interrupt-turn");
      QVERIFY(req["method"] != "thread-follower-start-turn");
    }
    QVERIFY(!read(temp.path() + "/requests.jsonl").contains("thread/resume"));
  }
  void desktopFramingAndStart_data() {
    QTest::addColumn<int>("stateVersion");
    QTest::newRow("v11") << 11;
    QTest::newRow("v13") << 13;
  }
  void desktopFramingAndStart() {
    QFETCH(int, stateVersion);
    DesktopFixture fixture(raw());
    fixture.stateVersion = stateVersion;
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "auto";
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QVERIFY(waitFor(
        [&] { return agent->desktop->watched["thread-test"].compatible; },
        1000));
    agent->refreshCatalog();
    auto result = agent->execute(command());
    QCOMPARE(result["turnId"], QJsonValue("desktop-turn"));
    QVERIFY(result["acknowledgedByDesktop"].toBool());
    int starts = 0;
    for (auto req : fixture.requests)
      if (req["method"] == "thread-follower-start-turn") {
        ++starts;
        QCOMPARE(req["version"], QJsonValue(2));
        QCOMPARE(req["targetClientId"], QJsonValue("synthetic-owner"));
      }
    QCOMPARE(starts, 1);
    QVERIFY(!read(temp.path() + "/requests.jsonl").contains("turn/start"));
  }
  void writerRejectionHandsOffOnlyBeforeSend() {
    setFixture({{"rejectWriter", true}});
    DesktopFixture fixture(raw());
    fixture.hideFirstOwner = true;
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "auto";
    agent->desktop->open(agent->settings);
    agent->refreshCatalog();
    auto result = agent->execute(command());
    QVERIFY(result["acknowledgedByDesktop"].toBool());
    QCOMPARE(fixture.ownerLookups, 2);
    QVERIFY(!read(temp.path() + "/requests.jsonl").contains("turn/start"));
  }
  void desktopOwnerRediscovery_data() {
    QTest::addColumn<QString>("scenario");
    for (const auto &scenario : {"owner-changed", "owner-disappeared",
                                 "rejected-again", "expired", "revoked",
                                 "new-owner-busy"})
      QTest::newRow(scenario) << QString(scenario);
  }
  void desktopUpdatesProgressDuringOwnerLookup() {
    DesktopFixture fixture(raw());
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "desktop";
    agent->desktop->open(agent->settings);
    agent->watch("thread-test");
    QVERIFY(waitFor([&] {
      return agent->desktop->watched["thread-test"].compatible;
    }, 1000));
    agent->watch("thread-test");
    QWebSocketServer server("Live updates", QWebSocketServer::NonSecureMode);
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    QList<Object> events;
    QWebSocket *peer = nullptr;
    connect(&server, &QWebSocketServer::newConnection, &server, [&] {
      peer = server.nextPendingConnection();
      connect(peer, &QWebSocket::textMessageReceived, &server,
              [&](const QString &text) {
        const auto message = parse(text.toUtf8()).toObject();
        if (message["type"] == "device.event") events.append(message);
      });
    });
    agent->credentials["relayUrl"] = "http://127.0.0.1:" + QString::number(server.serverPort());
    agent->connectRelay();
    QVERIFY(waitFor([&] { return peer && agent->relay->state() == QAbstractSocket::ConnectedState; }, 1000));
    auto state = [&] { return agent->snapshot["threads"].toObject()["thread-test"].toObject(); };
    bool runningPublished = false, completedPublished = false;
    const Object prompt{{"id", "prompt"}, {"type", "userMessage"},
                        {"content", Array{Object{{"type", "text"}, {"text", "new phone message"}}}}};
    const Object turn{{"id", "live-turn"}, {"status", "inProgress"}, {"items", Array{prompt}}};
    fixture.onOwnerLookup = [&] {
      // A different conversation's discovery wait must not hold back received
      // messages, final replies, or the active -> idle transition.
      fixture.patch(Array{
        Object{{"op", "replace"}, {"path", Array{"threadRuntimeStatus", "type"}}, {"value", "active"}},
        Object{{"op", "replace"}, {"path", Array{"turns"}},
               {"value", Array{turn}}}}, 0, 1);
      runningPublished = waitFor([&] { return state()["status"] == "active"; }, 600);
      fixture.patch(Array{
        Object{{"op", "replace"}, {"path", Array{"threadRuntimeStatus", "type"}}, {"value", "idle"}},
        Object{{"op", "replace"}, {"path", Array{"turns", 0, "status"}}, {"value", "completed"}},
        Object{{"op", "add"}, {"path", Array{"turns", 0, "items", 1}},
               {"value", Object{{"id", "reply"}, {"type", "agentMessage"}, {"text", "finished"}}}}}, 1, 2);
      completedPublished = waitFor([&] {
        return state()["status"] == "idle" &&
          state()["turns"].toArray().size() == 1 &&
          state()["turns"].toArray()[0].toObject()["items"].toArray().size() == 2;
      }, 600);
    };
    agent->depth = 1;
    agent->relayMessage({{"type", "command"}, {"command", command()}});
    QVERIFY(agent->desktop->follow("unrelated-thread"));
    QVERIFY(runningPublished);
    QVERIFY(completedPublished);
    QVERIFY(waitFor([&] { return events.size() >= 2; }, 500));
    const auto live = events[0]["event"].toObject()["change"].toObject()["thread"].toObject();
    QCOMPARE(live["activeTurnId"], QJsonValue("live-turn"));
    QCOMPARE(live["turns"].toArray()[0].toObject()["items"].toArray()[0].toObject()["text"], QJsonValue("new phone message"));
    QCOMPARE(agent->depth, 1);
    QCOMPARE(agent->commandQueue.size(), 1);
    QCOMPARE(fixture.acceptedStarts, 0);
    for (const auto &request : fixture.requests)
      QVERIFY(!request["method"].toString().startsWith("thread-follower-"));
    agent->depth = 0;
  }
  void agentCreatedThreadPublishesDuringOwnerLookup() {
    DesktopFixture fixture(raw());
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "auto";
    agent->desktop->open(agent->settings);
    agent->refreshCatalog();
    auto create = command("thread.create");
    create["payload"] = Object{{"type", "thread.create"}, {"projectId", "project-test"}};
    const auto id = agent->execute(create)["threadId"].toString();
    QVERIFY(agent->owned.contains(id));

    QWebSocketServer server("Agent live updates", QWebSocketServer::NonSecureMode);
    QVERIFY(server.listen(QHostAddress::LocalHost, 0));
    QList<Object> events;
    QWebSocket *peer = nullptr;
    connect(&server, &QWebSocketServer::newConnection, &server, [&] {
      peer = server.nextPendingConnection();
      connect(peer, &QWebSocket::textMessageReceived, &server, [&](const QString &wire) {
        const auto message = parse(wire.toUtf8()).toObject();
        const auto change = message["event"].toObject()["change"].toObject();
        const auto thread = change["thread"].toObject();
        if (thread["id"] == id)
          events.append(thread);
      });
    });
    agent->credentials["relayUrl"] =
        "http://127.0.0.1:" + QString::number(server.serverPort());
    agent->connectRelay();
    QTRY_VERIFY(peer && agent->relay->state() == QAbstractSocket::ConnectedState);

    const Object turn{{"id", "live-turn"}, {"status", "inProgress"}};
    const Object prompt{{"id", "prompt"}, {"type", "userMessage"}, {"clientId", "phone-send"},
                        {"content", Array{Object{{"type", "text"}, {"text", "my message"}}}}};
    const Object reply{{"id", "reply"}, {"type", "agentMessage"}, {"text", "hello world!"}};
    const auto event = [&](const QString &method, Object params) {
      params["threadId"] = id;
      return Object{{"method", method}, {"params", params}};
    };
    const auto notify = [&](Array values) {
      agent->rpc->call("fixture/notify", {{"events", values}});
    };
    const auto itemUpdate = [&](const QString &method, const Object &item) {
      return event(method, {{"turnId", "live-turn"}, {"item", item}});
    };
    const auto delta = [&](const QString &fragment) {
      return event("item/agentMessage/delta",
                   {{"turnId", "live-turn"}, {"itemId", "reply"}, {"delta", fragment}});
    };
    const auto assertUpdate = [&](qsizetype count) {
      QVERIFY(waitFor([&] { return events.size() >= count; }, 420));
      QCOMPARE(events.size(), count);
    };
    const auto items = [](const Object &thread) {
      return thread["turns"].toArray().last().toObject()["items"].toArray();
    };
    const Object finished = merged(turn, {{"status", "completed"}, {"durationMs", 640},
                                           {"itemsView", "summary"}, {"items", Array{reply}}});

    bool deliveredInLookup = false;
    fixture.hideOwner = true;
    fixture.onOwnerLookup = [&] {
      notify({event("turn/started", {{"turn", turn}}),
              itemUpdate("item/started", prompt), itemUpdate("item/completed", prompt)});
      assertUpdate(1);
      QVERIFY(!events.isEmpty());
      QCOMPARE(events.last()["activeTurnId"], QJsonValue("live-turn"));
      QVERIFY(!events.last()["turns"].toArray().last().toObject().contains("errors"));
      QCOMPARE(items(events.last()).size(), 1);
      QCOMPARE(items(events.last())[0].toObject()["clientMessageId"], QJsonValue("phone-send"));
      notify({delta("hello")});
      assertUpdate(2);
      QCOMPARE(items(events.last()).last().toObject()["text"], QJsonValue("hello"));
      notify({delta(" world")});
      assertUpdate(3);
      QCOMPARE(items(events.last()).last().toObject()["text"], QJsonValue("hello world"));
      notify({itemUpdate("item/completed", reply),
              event("turn/completed", {{"turn", finished}}), delta(" duplicate")});
      assertUpdate(4);
      QCOMPARE(events.last()["status"], QJsonValue("idle"));
      QCOMPARE(items(events.last()).size(), 2);
      QCOMPARE(items(events.last())[0].toObject()["text"], QJsonValue("my message"));
      QCOMPARE(items(events.last())[1].toObject()["text"], QJsonValue("hello world!"));
      deliveredInLookup = true;
    };
    agent->depth = 1;
    QVERIFY(!agent->desktop->follow("unrelated-thread"));
    agent->depth = 0;
    QVERIFY(deliveredInLookup);
    QVERIFY(!read(temp.path() + "/requests.jsonl").contains("thread/turns/list"));

    // A read can still reflect the start of the turn, even after the end
    // notification. The published reply and status must never roll back.
    auto state = fixtureState();
    auto thread = state["thread"].toObject();
    thread["id"] = id;
    thread["status"] = Object{{"type", "active"}};
    Array staleItems{prompt};
    for (int i = 0; i < MaxLiveTurnItems; ++i)
      staleItems.append(Object{{"id", QString::number(i)}, {"type", "reasoning"}});
    setFixture({{"thread", thread}, {"turns", Array{merged(turn, {{"items", staleItems}})}}});
    agent->watch(id);
    auto live = agent->snapshot["threads"].toObject()[id].toObject();
    QCOMPARE(live["status"], QJsonValue("idle"));
    QCOMPARE(items(live).size(), MaxLiveTurnItems);
    QCOMPARE(items(live).first().toObject()["id"], QJsonValue("prompt"));
    QCOMPARE(items(live).last().toObject()["text"], QJsonValue("hello world!"));

    thread["status"] = Object{{"type", "idle"}};
    const Object tool{{"id", "tool"}, {"type", "reasoning"}, {"summary", Array{"example"}}};
    setFixture({{"thread", thread}, {"turns", Array{merged(finished, {
        {"itemsView", "full"}, {"items", Array{prompt, tool, reply}}})}}});
    agent->watch(id);
    live = agent->snapshot["threads"].toObject()[id].toObject();
    QCOMPARE(live["status"], QJsonValue("idle"));
    QCOMPARE(items(live).size(), 3);
    QCOMPARE(items(live)[1].toObject()["id"], QJsonValue("tool"));
    QVERIFY(!agent->headlessTurns.contains(id));
  }
  void desktopSubscriptionRecovery_data() {
    QTest::addColumn<QString>("scenario");
    for (const auto &scenario : {"silent", "owner-replaced", "owner-disconnected", "missing-initial-snapshot"})
      QTest::newRow(scenario) << QString(scenario);
  }
  void desktopSubscriptionRecovery() {
    QFETCH(QString, scenario);
    DesktopFixture fixture(raw());
    fixture.sendSnapshots = scenario != "missing-initial-snapshot";
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "desktop";
    agent->desktop->open(agent->settings);
    agent->watch("thread-test");
    if (fixture.sendSnapshots) {
      QVERIFY(waitFor([&] { return agent->desktop->watched["thread-test"].compatible; }, 1000));
      agent->watch("thread-test");
    }
    const auto oldOwner = fixture.owner;
    auto &watch = agent->desktop->watched["thread-test"];
    watch.receivedAt = now() - 31000;
    fixture.raw["threadRuntimeStatus"] = Object{{"type", "active"}};
    fixture.raw["turns"] = Array{Object{{"id", "recovered-turn"}, {"status", "inProgress"}, {"items", Array{}}}};
    fixture.sendSnapshots = true;
    if (scenario.startsWith("owner-")) fixture.owner = "replacement-owner";
    if (scenario == "owner-disconnected") {
      fixture.send({{"type", "broadcast"}, {"method", "client-status-changed"},
                    {"params", Object{{"clientId", oldOwner}, {"status", "disconnected"}}}});
      QVERIFY(waitFor([&] {
        return agent->snapshot["threads"].toObject()["thread-test"].toObject()["status"] == "unavailable";
      }, 1000));
    }
    if (scenario == "missing-initial-snapshot") watch.resubscribeAt = now() - 3100;
    agent->watch("thread-test");
    if (scenario == "owner-replaced") {
      QVERIFY(waitFor([&] { return agent->desktop->watched["thread-test"].resubscribeAt > 0; }, 500));
      agent->desktop->watched["thread-test"].resubscribeAt = now() - 3100;
      agent->watch("thread-test");
    }
    QVERIFY(waitFor([&] {
      return agent->snapshot["threads"].toObject()["thread-test"].toObject()["activeTurnId"] == "recovered-turn";
    }, 1000));
    QCOMPARE(fixture.ownerLookups, scenario == "silent" ? 1 : 2);
    // Frames from a replaced owner cannot make the recovered task idle again.
    fixture.send({{"type", "broadcast"}, {"method", "thread-stream-state-changed"},
                  {"sourceClientId", "obsolete-owner"}, {"version", 11},
                  {"params", Object{{"conversationId", "thread-test"}, {"hostId", "local"},
                    {"change", Object{{"type", "snapshot"}, {"revision", 999}, {"conversationState", raw()}}}}}});
    QTest::qWait(150);
    QCOMPARE(agent->desktop->watched["thread-test"].raw["threadRuntimeStatus"].toObject()["type"], QJsonValue("active"));
    for (const auto &request : fixture.requests)
      QVERIFY(!request["method"].toString().startsWith("thread-follower-"));
  }
  void desktopEnrichmentCannotOverwriteNewerMessages_data() {
    QTest::addColumn<bool>("metadataOnly");
    QTest::newRow("full-state") << false;
    QTest::newRow("background-metadata") << true;
  }
  void desktopEnrichmentCannotOverwriteNewerMessages() {
    QFETCH(bool, metadataOnly);
    DesktopFixture fixture(raw());
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "desktop";
    agent->desktop->open(agent->settings);
    agent->watch("thread-test");
    QVERIFY(waitFor([&] { return agent->desktop->watched["thread-test"].compatible; }, 1000));
    agent->watch("thread-test");
    setFixture({{"delayedMethod", "thread/list"}, {"delayMs", 450}});
    agent->ensureRpc();
    QTimer::singleShot(50, &fixture, [&] {
      fixture.patch(Array{Object{{"op", "replace"},
        {"path", Array{"threadRuntimeStatus", "type"}}, {"value", "active"}}}, 0, 1);
    });
    bool publishedDuringEnrichment = false;
    QTimer::singleShot(300, &fixture, [&] {
      publishedDuringEnrichment = agent->snapshot["threads"].toObject()["thread-test"].toObject()["status"] == "active";
    });
    agent->updateThread("thread-test", metadataOnly);
    QVERIFY(publishedDuringEnrichment);
    QCOMPARE(agent->snapshot["threads"].toObject()["thread-test"].toObject()["status"], QJsonValue("active"));
  }
  void desktopOwnerRediscovery() {
    QFETCH(QString, scenario);
    DesktopFixture fixture(raw());
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "auto";
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QVERIFY(waitFor(
        [&] { return agent->desktop->watched["thread-test"].compatible; },
        1000));
    agent->refreshCatalog();
    auto cmd = command();
    fixture.owner = "replacement-owner";
    fixture.rejectStarts = scenario == "rejected-again";
    fixture.onOwnerLookup = [&] {
      if (scenario == "owner-disappeared")
        fixture.hideOwner = true;
      if (scenario == "revoked")
        agent->remoteGeneration++;
      if (scenario == "new-owner-busy")
        fixture.raw["threadRuntimeStatus"] = Object{{"type", "active"}};
    };
    // Expire the original command while waiting for the new owner's snapshot.
    if (scenario == "expired") {
      cmd["expiresAt"] = double(now() + 100);
      fixture.onOwnerLookup = [] { QTest::qWait(120); };
    }
    QString error;
    try {
      auto result = agent->execute(cmd);
      QVERIFY(result["acknowledgedByDesktop"].toBool());
      QCOMPARE(scenario, QString("owner-changed"));
    } catch (const Error &e) {
      error = e.code;
      QVERIFY(!e.uncertain);
    }
    const auto expected = scenario == "owner-changed" ? QString{}
        : scenario == "expired" ? QString("command-expired")
        : scenario == "revoked" ? QString("remote-disconnected")
        : scenario == "new-owner-busy" ? QString("thread-not-idle")
        : QString("desktop-owner-unavailable");
    QCOMPARE(error, expected);
    QCOMPARE(fixture.ownerLookups, 2);
    QCOMPARE(fixture.acceptedStarts, scenario == "owner-changed" ? 1 : 0);
    int starts = 0;
    for (const auto &request : fixture.requests)
      starts += request["method"] == "thread-follower-start-turn";
    QCOMPARE(starts, scenario == "owner-changed" || scenario == "rejected-again" ? 2 : 1);
    QVERIFY(!read(temp.path() + "/requests.jsonl").contains("turn/start"));
    if (scenario == "owner-disappeared") {
      const auto state = agent->snapshot["threads"].toObject()["thread-test"].toObject();
      QCOMPARE(state["status"], QJsonValue("unavailable"));
      QVERIFY(!state["ownerAvailable"].toBool());
    }
  }
  void unknownDesktopStartIsNotRetried() {
    DesktopFixture fixture(raw());
    fixture.disconnectStart = true;
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "auto";
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QVERIFY(waitFor(
        [&] { return agent->desktop->watched["thread-test"].compatible; },
        1000));
    agent->refreshCatalog();
    try {
      agent->execute(command());
      QFAIL("unknown start must not succeed");
    } catch (const Error &e) {
      QVERIFY(e.uncertain);
    }
    QVERIFY(!read(temp.path() + "/requests.jsonl").contains("turn/start"));
    int starts = 0;
    for (auto req : fixture.requests)
      starts += req["method"] == "thread-follower-start-turn";
    QCOMPARE(starts, 1);
  }
  void undeliveredApprovalCanMoveToNewOwner() {
    auto state = raw();
    state["threadRuntimeStatus"] = Object{{"type", "active"}};
    state["turns"] = Array{Object{{"id", "turn"}, {"status", "inProgress"},
                                   {"items", Array{}}}};
    state["requests"] = Array{Object{
        {"id", "approval"}, {"method", "item/commandExecution/requestApproval"},
        {"params", Object{{"threadId", "thread-test"}, {"turnId", "turn"},
                            {"command", "synthetic-command"}}}}};
    DesktopFixture fixture(state);
    qputenv("CODEX_REMOTE_DESKTOP_ENDPOINT", fixture.endpoint.toUtf8());
    agent->settings["runtime"] = "auto";
    agent->desktop->open(agent->settings);
    QVERIFY(agent->desktop->follow("thread-test"));
    QVERIFY(waitFor(
        [&] { return agent->desktop->watched["thread-test"].compatible; },
        1000));
    agent->refreshCatalog();
    fixture.owner = "replacement-owner";
    auto cmd = command("approval.respond");
    cmd["payload"] = Object{{"type", "approval.respond"},
                            {"threadId", "thread-test"}, {"turnId", "turn"},
                            {"requestId", "approval"}, {"decision", "accept"}};
    QVERIFY(agent->execute(cmd)["acknowledgedByDesktop"].toBool());
    QCOMPARE(fixture.ownerLookups, 2);
    int delivered = 0;
    for (const auto &request : fixture.requests)
      if (request["method"] == "thread-follower-command-approval-decision" &&
          request["targetClientId"] == fixture.owner)
        ++delivered;
    QCOMPARE(delivered, 1);
    QVERIFY_EXCEPTION_THROWN(agent->execute(cmd), Error);
    int after = 0;
    for (const auto &request : fixture.requests)
      after += request["method"] == "thread-follower-command-approval-decision" &&
               request["targetClientId"] == fixture.owner;
    QCOMPARE(after, 1);
  }
  void imageAndFileNamesWithSpacesAndParentheses() {
    auto path = temp.path() + QString::fromUtf8("/中文 image (1).png");
    save(path, QByteArray::fromHex(
                   "89504e470d0a1a0a00000000000000000000000000000000"));
    auto refs = agent->registerImages(
        "thread-test",
        {{"type", "agentMessage"}, {"text", "![Image](<" + path + ">)"}});
    QCOMPARE(refs.size(), 1);
    QVERIFY(
        !agent->readImage("thread-test", refs[0].toObject()["id"].toString())
             .isEmpty());
    auto url = QString::fromUtf8(QUrl::toPercentEncoding(path, "/:()"));
    auto inlineRefs = agent->registerImages(
        "thread-test",
        {{"type", "agentMessage"}, {"text", "![Image](" + url + ")"}});
    QCOMPARE(inlineRefs.size(), 1);
    QCOMPARE(inlineRefs[0].toObject()["id"], refs[0].toObject()["id"]);
    agent->observeFiles(
        "thread-test",
        {{"items", Array{Object{{"type", "agentMessage"},
                                {"text", "[File](<" + path + ">)"}}}}});
    QVERIFY(!agent->readFile({{"threadId", "thread-test"}, {"path", path}})
                 .isEmpty());
  }
  void previewOnlyStreamsObservedLoopback() {
    QWebSocketServer relay("Synthetic", QWebSocketServer::NonSecureMode);
    QVERIFY(relay.listen(QHostAddress::LocalHost, 0));
    QList<Object> messages;
    connect(&relay, &QWebSocketServer::newConnection, &relay, [&] {
      auto peer = relay.nextPendingConnection();
      connect(peer, &QWebSocket::textMessageReceived, &relay,
              [&](QString value) {
                messages.append(parse(value.toUtf8()).toObject());
              });
    });
    agent->credentials["relayUrl"] =
        "http://127.0.0.1:" + QString::number(relay.serverPort());
    agent->connectRelay();
    QVERIFY(waitFor([&] { return !messages.isEmpty(); }, 1000));
    QTcpServer local;
    QVERIFY(local.listen(QHostAddress::LocalHost, 0));
    int requests = 0;
    connect(&local, &QTcpServer::newConnection, &local, [&] {
      auto peer = local.nextPendingConnection();
      connect(peer, &QTcpSocket::readyRead, peer, [&, peer] {
        peer->readAll();
        ++requests;
        peer->write("HTTP/1.1 200 OK\r\nContent-Length: 5\r\nConnection: "
                    "close\r\n\r\nhello");
        peer->disconnectFromHost();
      });
      connect(peer, &QTcpSocket::disconnected, peer, &QObject::deleteLater);
    });
    auto origin = "http://127.0.0.1:" + QString::number(local.serverPort());
    agent->catalog["threads"] =
        Array{Object{{"id", "thread-test"}, {"archived", false}}};
    Object request{{"type", "preview.request"},
                   {"requestId", uuid()},
                   {"threadId", "thread-test"},
                   {"origin", origin},
                   {"path", "/"},
                   {"method", "GET"},
                   {"headers", Object{}}};
    agent->preview(request);
    QCOMPARE(requests, 0);
    agent->observeFiles("thread-test",
                        {{"items", Array{Object{{"type", "commandExecution"},
                                                {"output", origin}}}}});
    request["requestId"] = uuid();
    agent->preview(request);
    QVERIFY(waitFor([&] { return agent->previewOperations.isEmpty(); }, 3000));
    QCOMPARE(requests, 1);
    QVERIFY(waitFor(
        [&] {
          for (auto m : messages)
            if (m["requestId"] == request["requestId"] &&
                m["event"].toObject()["type"] == "end")
              return true;
          return false;
        },
        1000));
    QByteArray content;
    for (auto m : messages)
      if (m["requestId"] == request["requestId"] &&
          m["event"].toObject()["type"] == "data")
        content += QByteArray::fromBase64(
            m["event"].toObject()["data"].toString().toLatin1());
    QCOMPARE(content, QByteArray("hello"));
    agent->pause();
  }

  void previewWebSocketUsesValidHandshake_data() {
    QTest::addColumn<QString>("host");
    QTest::newRow("ipv4") << "127.0.0.1";
    QTest::newRow("localhost") << "localhost";
    QTest::newRow("ipv6") << "[::1]";
  }
  void previewWebSocketUsesValidHandshake() {
    QFETCH(QString, host);
    QWebSocketServer relay("Synthetic", QWebSocketServer::NonSecureMode);
    QVERIFY(relay.listen(QHostAddress::LocalHost, 0));
    QList<Object> events;
    connect(&relay, &QWebSocketServer::newConnection, &relay, [&] {
      auto peer = relay.nextPendingConnection();
      connect(peer, &QWebSocket::textMessageReceived, &relay, [&](QString text) {
        events.append(parse(text.toUtf8()).toObject());
      });
    });
    agent->credentials["relayUrl"] =
        "http://127.0.0.1:" + QString::number(relay.serverPort());
    agent->connectRelay();
    QVERIFY(waitFor([&] { return !events.isEmpty(); }, 1000));

    QTcpServer listener;
    if (!listener.listen(host == "[::1]" ? QHostAddress::LocalHostIPv6
                                         : QHostAddress::LocalHost, 0))
      QSKIP("Loopback family unavailable");
    QWebSocketServer upstream("Strict local service",
                             QWebSocketServer::NonSecureMode);
    upstream.setSupportedSubprotocols({"island.v1"});
    QByteArray handshake;
    connect(&listener, &QTcpServer::newConnection, &listener, [&] {
      auto peer = listener.nextPendingConnection();
      connect(peer, &QTcpSocket::readyRead, &listener, [&, peer] {
        auto bytes = peer->peek(16384);
        if (!bytes.contains("\r\n\r\n"))
          return;
        handshake = bytes;
        peer->disconnect(&listener);
        QList<QByteArray> hosts, origins;
        for (auto line : bytes.split('\n')) {
          if (line.toLower().startsWith("host:"))
            hosts.append(line.mid(5).trimmed());
          if (line.toLower().startsWith("origin:"))
            origins.append(line.mid(7).trimmed());
        }
        // Go net/http rejects duplicate Host headers. The game's origin
        // policy also requires the Origin authority to match Host.
        if (hosts.size() != 1 || origins.size() != 1 ||
            QUrl(QString::fromLatin1(origins[0])).authority().toLatin1() !=
                hosts[0]) {
          peer->readAll();
          peer->write("HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\n\r\n");
          peer->disconnectFromHost();
          return;
        }
        upstream.handleConnection(peer);
      });
    });
    QWebSocket *local = nullptr;
    connect(&upstream, &QWebSocketServer::newConnection, &upstream, [&] {
      local = upstream.nextPendingConnection();
      connect(local, &QWebSocket::textMessageReceived, &upstream,
              [&](QString text) { local->sendTextMessage(text); });
      connect(local, &QWebSocket::binaryMessageReceived, &upstream,
              [&](QByteArray bytes) { local->sendBinaryMessage(bytes); });
    });
    const auto origin = "http://" + host + ":" +
                        QString::number(listener.serverPort());
    agent->catalog["threads"] =
        Array{Object{{"id", "thread-test"}, {"archived", false}}};
    agent->observeFiles("thread-test",
                        {{"items", Array{Object{{"type", "commandExecution"},
                                                {"output", origin}}}}});
    const auto id = uuid();
    auto eventOf = [&](const QString &type) {
      for (auto message : events)
        if (message["requestId"] == id &&
            message["event"].toObject()["type"] == type)
          return message["event"].toObject();
      return Object{};
    };
    agent->preview({{"type", "preview.ws.open"}, {"requestId", id},
                    {"threadId", "thread-test"}, {"origin", origin},
                    {"path", "/ws?game=island"},
                    {"protocols", Array{"island.v1"}}});
    QVERIFY(waitFor([&] { return !eventOf("ws.open").isEmpty() ||
                                !eventOf("error").isEmpty(); }, 3000));
    QVERIFY2(!eventOf("ws.open").isEmpty(), handshake.constData());
    QCOMPARE(eventOf("ws.open")["protocol"], QJsonValue("island.v1"));
    QVERIFY(handshake.startsWith("GET /ws?game=island HTTP/1.1\r\n"));
    QVERIFY(local);
    QVERIFY(local->peerAddress().isLoopback());
    for (bool binary : {false, true}) {
      events.clear();
      const auto bytes = binary ? QByteArray::fromHex("00ff8010")
                                : QString::fromUtf8("登录小岛").toUtf8();
      agent->preview({{"type", "preview.ws.data"}, {"requestId", id},
                      {"data", QString::fromLatin1(bytes.toBase64())},
                      {"binary", binary}});
      QVERIFY(waitFor([&] { return !eventOf("ws.data").isEmpty(); }, 1000));
      QCOMPARE(eventOf("ws.data")["binary"], QJsonValue(binary));
      QCOMPARE(QByteArray::fromBase64(eventOf("ws.data")["data"]
                                         .toString().toLatin1()), bytes);
    }
    events.clear();
    local->close();
    QVERIFY(waitFor([&] { return !eventOf("ws.close").isEmpty(); }, 1000));
    QVERIFY(waitFor([&] { return agent->previewOperations.isEmpty(); }, 1000));
    agent->pause();
  }

  void previewWebSocketFailureReleasesOperation() {
    QTcpServer upstream;
    QVERIFY(upstream.listen(QHostAddress::LocalHost, 0));
    int requests = 0;
    connect(&upstream, &QTcpServer::newConnection, &upstream, [&] {
      auto peer = upstream.nextPendingConnection();
      connect(peer, &QTcpSocket::readyRead, peer, [&, peer] {
        if (!peer->peek(16384).contains("\r\n\r\n"))
          return;
        peer->readAll();
        ++requests;
        peer->write("HTTP/1.1 403 Forbidden\r\nContent-Length: 0\r\n\r\n");
        peer->disconnectFromHost();
      });
      connect(peer, &QTcpSocket::disconnected, peer, &QObject::deleteLater);
    });
    const auto origin = "http://localhost:" + QString::number(upstream.serverPort());
    agent->catalog["threads"] =
        Array{Object{{"id", "thread-test"}, {"archived", false}}};
    Object request{{"type", "preview.ws.open"}, {"requestId", uuid()},
                   {"threadId", "thread-test"}, {"origin", origin},
                   {"path", "/ws"}};
    agent->preview(request);
    QVERIFY(agent->previewOperations.isEmpty());
    QCOMPARE(requests, 0);
    agent->observeFiles("thread-test",
                        {{"items", Array{Object{{"type", "commandExecution"},
                                                {"output", origin}}}}});
    request["requestId"] = uuid();
    agent->preview(request);
    QVERIFY(waitFor([&] { return requests == 1 &&
                                agent->previewOperations.isEmpty(); }, 3000));
    request["requestId"] = uuid();
    agent->preview(request);
    agent->preview({{"type", "preview.cancel"},
                    {"requestId", request["requestId"]}});
    QVERIFY(agent->previewOperations.isEmpty());
  }

  void realIsolatedWriterRelease() {
    if (!qEnvironmentVariableIsSet("CODEXER_NATIVE_REAL_WRITER"))
      QSKIP("Enable explicit isolated Codex probe");
    agent->settings["codexBinary"] = QString{};
    auto binary = executable(agent->settings);
    agent->settings["codexBinary"] = binary;
    agent->ensureRpc();
    auto started =
        agent->rpc->call("thread/start", {{"cwd", temp.path()},
                                          {"sandbox", "read-only"},
                                          {"approvalPolicy", "on-request"}});
    auto id = started["thread"].toObject()["id"].toString();
    QVERIFY(!id.isEmpty());
    agent->rpc->call(
        "thread/inject_items",
        {{"threadId", id},
         {"items",
          Array{Object{
              {"type", "message"},
              {"role", "user"},
              {"content",
               Array{Object{
                   {"type", "input_text"},
                   {"text", "isolated history, no model request"}}}}}}}});
    Rpc other;
    other.start(agent->settings);
    bool blocked = false;
    try {
      other.call("thread/resume", {{"threadId", id}});
    } catch (const Error &e) {
      blocked = e.code == "thread-writer-busy";
    }
    QVERIFY(blocked);
    agent->owned.insert(id);
    agent->acquired[id] = now() - 10000;
    auto released = agent->release(true);
    QCOMPARE(released["released"], QJsonValue(1));
    auto resumed = other.call("thread/resume", {{"threadId", id}});
    QCOMPARE(resumed["thread"].toObject()["id"], QJsonValue(id));
    save(temp.path() + "/real-writer-result.json",
         json(Object{{"binary", binary},
                     {"sameThread", true},
                     {"released", released},
                     {"threadId", id}}));
  }
};
} // namespace Native
int main(int argc, char **argv) {
  QCoreApplication app(argc, argv);
  if (app.arguments().contains("app-server"))
    return Native::fixtureServer();
  if (app.arguments().size() == 4 && app.arguments()[1] == "--project-transfer-worker") {
    auto config = Native::parse(Native::read(app.arguments()[2])).toObject();
    Native::ProjectTransferTask task(config["credentials"].toObject(), config["job"].toObject(), config["cache"].toString(), config["roots"].toArray(), nullptr);
    QObject::connect(&task, &QThread::finished, &app, [&] {Native::save(app.arguments()[3], Native::json(task.outcome)); app.quit();});
    task.start(); auto result = app.exec(); task.wait(); return result;
  }
  if (app.arguments().size() == 4 &&
      app.arguments()[1] == "--protocol-fixtures") {
    Native::Array results;
    for (auto value :
         Native::parse(Native::read(app.arguments()[2])).toArray()) {
      auto job = value.toObject();
      if (job["kind"] == "command")
        results.append(Native::validCommand(job["value"].toObject()));
      else if (job["kind"] == "thread")
        results.append(Native::normalizeThread(job["value"].toObject(), 0));
      else if (job["kind"] == "history")
        results.append(Native::normalizeTurn(job["value"].toObject(), true,
                                             "thread-test"));
      else if (job["kind"] == "subAgentUsage") {
        const auto value = job["value"].toObject();
        Native::SubAgentUsageReader reader;
        Native::Object usage;
        for (int i = 0; i < value["iterations"].toInt(1); ++i) {
          qint64 budget = 4 * 1024 * 1024;
          usage = reader.readUsage(value["home"].toString(), value["id"].toString(),
              value["parent"].toString(), value["path"].toString(),
              value["indexedTotal"].toDouble(-1), budget);
        }
        results.append(usage);
      }
      else if (job["kind"] == "approval")
        results.append(Native::approval(job["value"].toObject()));
      else if (job["kind"] == "localFilePath") {
        auto value = job["value"].toObject();
        auto path = Native::localFilePath(value["value"].toString(),
                                          value["encoded"].toBool(true));
        results.append(path.isEmpty() ? QJsonValue(QJsonValue::Null)
                                       : QJsonValue(path));
      }
      else if (job["kind"] == "htmlPreviewPaths") {
        Native::Array paths;
        for (const auto &path : Native::htmlPreviewPaths(
                 job["value"].toObject()["source"].toString()))
          paths.append(path);
        results.append(paths);
      }
    }
    Native::save(app.arguments()[3], Native::json(results));
    return 0;
  }
  Native::NativeTests tests;
  return QTest::qExec(&tests, argc, argv);
}
#include "native_tests.moc"
