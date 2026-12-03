#include "native.h"
namespace Native {
QSqlQuery sql(QSqlDatabase &db, const QString &query,
              const QVariantList &values) {
  QSqlQuery q(db);
  if (!q.prepare(query))
    throw Error("journal-query-failed");
  for (const auto &v : values)
    q.addBindValue(v);
  if (!q.exec())
    throw Error("journal-write-failed");
  return q;
}
Array Service::recordTurnErrors(const QString &threadId, const QString &turnId,
                                const Array &incoming) {
  if (!journal.isOpen() || turnId.isEmpty() || turnId == "unknown")
    return incoming;
  auto result = incoming;
  try {
    auto query = sql(journal, "SELECT events FROM turn_errors WHERE thread_id=? AND turn_id=?",
                     {threadId, turnId});
    const auto saved = query.next() ? parse(query.value(0).toByteArray()).toArray() : Array{};
    query.finish();
    result = mergeTurnErrors(saved, incoming);
    if (result != saved) {
      sql(journal, "INSERT OR REPLACE INTO turn_errors(thread_id,turn_id,events) VALUES(?,?,?)",
          {threadId, turnId, QString::fromUtf8(json(result))});
      if (saved.isEmpty())
        sql(journal, "DELETE FROM turn_errors WHERE rowid IN "
                     "(SELECT rowid FROM turn_errors ORDER BY rowid DESC LIMIT -1 OFFSET 1024)");
    }
  } catch (...) {
    log("turn-error-record-failed");
  }
  return result;
}

void Service::openJournal() {
  if (journal.isOpen())
    return;
  dataDirectory = directory + "/agent/" + credentials["deviceId"].toString();
  QDir().mkpath(dataDirectory);
  journal = QSqlDatabase::addDatabase("QSQLITE", "commands-" + uuid());
  journal.setDatabaseName(dataDirectory + "/commands.sqlite");
  if (!journal.open())
    throw Error("journal-open-failed");
  sql(journal, "PRAGMA journal_mode=WAL");
  sql(journal, "PRAGMA synchronous=FULL");
  sql(journal, "CREATE TABLE IF NOT EXISTS commands (key TEXT PRIMARY KEY, "
               "hash TEXT NOT NULL, state TEXT NOT NULL, result TEXT)");
  sql(journal, "CREATE TABLE IF NOT EXISTS native_commands (key TEXT PRIMARY "
               "KEY, hash TEXT NOT NULL, state TEXT NOT NULL, result TEXT)");
  sql(journal, "CREATE TABLE IF NOT EXISTS queued_messages (id TEXT PRIMARY "
               "KEY, thread_id TEXT NOT NULL, text TEXT NOT NULL, images TEXT "
               "NOT NULL, created_at INTEGER NOT NULL, status TEXT NOT NULL)");
  sql(journal, "CREATE TABLE IF NOT EXISTS turn_errors (thread_id TEXT NOT NULL, "
               "turn_id TEXT NOT NULL, events TEXT NOT NULL, PRIMARY KEY(thread_id,turn_id))");
  auto columns = sql(journal, "PRAGMA table_info(queued_messages)");
  bool attachments = false;
  while (columns.next())
    attachments |= columns.value(1).toString() == "attachments";
  if (!attachments)
    sql(journal, "ALTER TABLE queued_messages ADD COLUMN attachments TEXT NOT "
                 "NULL DEFAULT '[]'");
  sql(journal,
      "UPDATE native_commands SET state='unknown' WHERE state='pending'");
  sql(journal, "UPDATE commands SET state='unknown' WHERE state='pending'");
  sql(journal,
      "UPDATE queued_messages SET status='failed' WHERE status='sending'");
  usage = QSqlDatabase::addDatabase("QSQLITE", "usage-" + uuid());
  usage.setDatabaseName(dataDirectory + "/usage.sqlite");
  if (!usage.open())
    throw Error("usage-journal-open-failed");
  sql(usage, "PRAGMA journal_mode=WAL");
  sql(usage,
      "CREATE TABLE IF NOT EXISTS turn_usage (thread_id TEXT NOT NULL, turn_id "
      "TEXT NOT NULL, value TEXT NOT NULL, PRIMARY KEY(thread_id,turn_id))");
  sql(usage, "UPDATE turn_usage SET value=json_set(value,'$.state','partial') "
             "WHERE json_extract(value,'$.state')='running'");
}
void Service::connectAgent() {
  if (credentials.isEmpty())
    throw Error("请先登录账号。");
  try {
    auto session =
        parse(
            http("GET",
                 "/v1/agent/" + credentials["deviceId"].toString() + "/session",
                 {}, 65536, 10000))
            .toObject();
    if (session["active"] != true)
      throw Error("session-invalid");
    applyThreadLimit(session.value("threadLimit"));
    if (session["expiresAt"].isDouble()) {
      credentials["expiresAt"] = session["expiresAt"];
      storeCredentials(credentials);
      view["expiresAt"] = session["expiresAt"];
    }
  } catch (const Error &e) {
    if (e.code == "http-401") {
      pause();
      clearCredentials(false);
      throw Error("session-invalid");
    }
    throw;
  }
  openJournal();
  if (snapshot.isEmpty()) {
    Object caps{{"observe", true},
                {"startTurn", true},
                {"interrupt", true},
                {"continueTurn", true},
                {"editMessage", true},
                {"forkThread", true},
                {"activeSettingsUpdate", true},
                {"approvals", true},
                {"userInput", true},
                {"modelUpdate", true},
                {"effortUpdate", true},
                {"collaborationModeUpdate", true},
                {"permissionsUpdate", true},
                {"mcpApprovals", true},
                {"images", true},
                {"maxImages", MaxInputImages},
                {"maxVideoBytes", double(MaxVideoBytes)},
                {"subAgents", true},
                {"runtimeRefresh", true}};
#if defined(Q_OS_WIN) || defined(Q_OS_MACOS)
    caps["desktopRestart"] = true;
#endif
    snapshot = {{"protocolVersion", 1},
                {"deviceId", credentials["deviceId"]},
                {"epoch", uuid()},
                {"lastSeq", 0},
                {"generatedAt", double(now())},
                {"hostname", QSysInfo::machineHostName()},
                {"platform", platform()},
                {"agentVersion", CODEXER_AGENT_VERSION},
                {"runtime", Object{{"kind", "official-app-server"},
                                   {"connected", false},
                                   {"experimental", true},
                                   {"capabilities", caps}}},
                {"threads", Object{}}};
  }
  paused = false;
  allowed = true;
  reconnectAttempt = 0;
  lastRetry = 0;
  view["phase"] = "connecting";
  publish();
  if (settings["runtime"] != "headless")
    try {
      desktop->open(settings);
    } catch (...) {
    }
  ensureRpc();
  connectRelay();
  refreshCatalog();
  lastCatalog = now();
  log("agent-started");
  status();
  try {
    checkUpdate();
  } catch (...) {
  }
}
void Service::pause() {
  stopProjectTransfers();
  paused = true;
  ++remoteGeneration;
  commandQueue.clear();
  fileReadQueue.clear();
  for (const auto &operation : previewOperations)
    if (operation)
      operation->deleteLater();
  previewOperations.clear();
  if (relay) {
    auto old = relay;
    relay = nullptr;
    old->close(QWebSocketProtocol::CloseCodeNormal, "user-disconnected");
    old->deleteLater();
  }
  view["phase"] = credentials.isEmpty() ? "signed-out" : "disconnected";
  publish();
  status();
}
void Service::closeAgent() {
  if (maintenance)
    maintenance->stop();
  pause();
  if (rpc) {
    auto old = rpc;
    rpc = nullptr;
    delete old;
  }
  if (desktop)
    desktop->stop();
  if (usage.isOpen()) {
    try {
      sql(usage,
          "UPDATE turn_usage SET value=json_set(value,'$.state','partial') "
          "WHERE json_extract(value,'$.state')='running'");
    } catch (...) {
    }
    auto name = usage.connectionName();
    usage.close();
    usage = {};
    QSqlDatabase::removeDatabase(name);
  }
  if (journal.isOpen()) {
    auto name = journal.connectionName();
    journal.close();
    journal = {};
    QSqlDatabase::removeDatabase(name);
  }
  snapshot = {};
  threadLimit = DefaultSyncedThreads;
  catalog = {};
  rawThreads.clear();
  effectiveSettings.clear();
  pendingRequests.clear();
  clearTurnUpdates();
  tokenUsage.clear();
  owned.clear();
  newThreads.clear();
  acquired.clear();
  busyTurns.clear();
  dirtyThreads.clear();
  liveUpdates.clear();
  headlessTurns.clear();
  backgroundThreads.clear();
  foregroundRefreshes = 0;
  idleReads.clear();
  desktopThreads.clear();
  awaitingQueue.clear();
  commandQueue.clear();
  fileReadQueue.clear();
  usageObservations.clear();
  agentDetails.clear();
  agentDetailsAt.clear();
  imageSources.clear();
  completedTurns.clear();
  answeredRequests.clear();
  fileSources.clear();
  previewOrigins.clear();
  deletionPlans.clear();
  if (maintenance && !stopping)
    maintenance->start();
}
bool Service::active() const {
  if (!busyTurns.isEmpty() || refreshing)
    return true;
  auto threads = snapshot["threads"].toObject();
  for (const auto &v : threads) {
    auto t = v.toObject();
    if (t["status"] == "active" || !t["requests"].toArray().isEmpty())
      return true;
    for (const auto &a : t["subAgents"].toArray())
      if (QStringList{"running", "pendingInit"}.contains(
              a.toObject()["status"].toString()))
        return true;
  }
  return false;
}
void Service::status() {
  if (view.isEmpty())
    return;
  lastStatus = now();
  // Status may be requested before connectAgent creates the canonical snapshot.
  // Read through a const view so missing keys cannot create a partial snapshot.
  const auto current = snapshot;
  auto threads = current["threads"].toObject();
  int count = 0;
  for (const auto &v : threads)
    if (v.toObject()["status"] == "active")
      ++count;
  count = qMax(count, busyTurns.size());
  bool connected =
      relay && relay->state() == QAbstractSocket::ConnectedState && !paused;
  auto runtime = current["runtime"].toObject();
  Object status{{"relayConnected", connected},
                {"paused", paused},
                {"sessionValid", allowed},
                {"desktopConnected", desktop && desktop->connected},
                {"runtime", runtime["kind"].toString("official-app-server")},
                {"runtimeConnected", runtime["connected"].toBool()},
                {"activeTasks", count},
                {"threads", threads.size()},
                {"threadLimit", threadLimit},
                {"updatedAt", double(now())}};
  status["fileTransfers"] = Object{{"requests", double(fileReadCount)}, {"bytes", double(fileReadBytes)}, {"queueWaitMsTotal", double(fileQueueMs)}, {"queueWaitMsMax", double(fileQueueMaxMs)}, {"readAndEncodeMsTotal", double(fileReadMs)}, {"readAndEncodeMsMax", double(fileReadMaxMs)}, {"queued", fileReadQueue.size()}};
  view["status"] = status;
  view["phase"] = credentials.isEmpty() ? "signed-out"
                  : paused              ? "disconnected"
                  : connected           ? "connected"
                                        : "reconnecting";
  publish();
  if (!dataDirectory.isEmpty())
    try {
      Array list;
      for (const auto &v : threads) {
        auto t = v.toObject();
        Array turns;
        for (const auto &value : t["turns"].toArray()) {
          const auto turn = value.toObject();
          turns.append(Object{{"id", turn["id"]}, {"status", turn["status"]},
                              {"items", turn["items"].toArray().size()}});
        }
        const auto watch = desktop ? desktop->watched.value(t["id"].toString())
                                   : Desktop::Watch{};
        list.append(Object{{"id", t["id"]},
                           {"status", t["status"]},
                           {"activeTurnId", t["activeTurnId"]},
                           {"revision", t["revision"]},
                           {"desktopRevision", double(watch.revision)},
                           {"desktopReceivedAt", double(watch.receivedAt)},
                           {"turns", turns},
                           {"requests", t["requests"].toArray().size()}});
      }
      save(dataDirectory + "/status.json",
           json(merged(status, {{"deviceId", current["deviceId"]},
                                {"epoch", current["epoch"]},
                                {"lastSeq", current["lastSeq"]},
                                {"threads", list}})));
    } catch (...) {
    }
}
void Service::connectRelay() {
  if (paused || !allowed || relay || credentials.isEmpty())
    return;
  QUrl url(credentials["relayUrl"].toString());
  url.setPath("/v1/ws/device");
  url.setScheme(url.scheme() == "https" ? "wss" : "ws");
  auto socket =
      new QWebSocket(QString{}, QWebSocketProtocol::VersionLatest, this);
  relay = socket;
  socket->setMaxAllowedIncomingMessageSize(8 * 1024 * 1024);
  socket->setMaxAllowedIncomingFrameSize(8 * 1024 * 1024);
  QNetworkRequest request(url);
  request.setRawHeader("Authorization",
                       "Bearer " + credentials["session"].toString().toUtf8());
  request.setRawHeader("x-device-id",
                       credentials["deviceId"].toString().toUtf8());
  connect(socket, &QWebSocket::connected, this, [this, socket] {
    if (relay != socket)
      return;
    lastPong = now();
    send({{"type", "device.snapshot"}, {"snapshot", snapshot}});
    status();
  });
  connect(socket, &QWebSocket::pong, this,
          [this](quint64, const QByteArray &) { lastPong = now(); });
  connect(socket, &QWebSocket::textMessageReceived, this,
          [this, socket](const QString &text) {
            if (relay != socket || paused)
              return;
            try {
              relayMessage(parse(text.toUtf8()).toObject());
            } catch (...) {
              socket->close(QWebSocketProtocol::CloseCodePolicyViolated,
                            "invalid-message");
            }
          });
  connect(socket, &QWebSocket::disconnected, this, [this, socket] {
    if (relay != socket)
      return;
    auto code = int(socket->closeCode());
    ++remoteGeneration;
    commandQueue.clear();
    fileReadQueue.clear();
    relay = nullptr;
    socket->deleteLater();
    if (code == 4001 || code == 4003) {
      allowed = false;
      paused = true;
      log("account-session-ended-login-again");
    } else if (QList<int>{1002, 1003, 1007, 1008, 1009}.contains(code)) {
      paused = true;
      view["error"] = "服务器拒绝设备消息，请更新服务器或连接器后重新连接。";
      log("relay-rejected-policy");
    }
    lastRetry = now() + qMin(30000, 1000 * (1 << qMin(reconnectAttempt++, 5)));
    status();
  });
  connect(socket, &QWebSocket::errorOccurred, this,
          [this, socket](QAbstractSocket::SocketError) {
            if (relay != socket)
              return;
            log("relay-unavailable");
            if (socket->state() == QAbstractSocket::UnconnectedState) {
              ++remoteGeneration;
              commandQueue.clear();
              fileReadQueue.clear();
              relay = nullptr;
              socket->deleteLater();
              lastRetry =
                  now() +
                  qMin(30000, 1000 * (1 << qMin(reconnectAttempt++, 5)));
            }
          });
  socket->open(request);
}
void Service::send(const Object &message) {
  if (paused || !relay || relay->state() != QAbstractSocket::ConnectedState)
    return;
  auto bytes = json(message);
  if (bytes.size() > 8 * 1024 * 1024 ||
      relay->bytesToWrite() > 16 * 1024 * 1024) {
    relay->close(QWebSocketProtocol::CloseCode(1013), "backpressure");
    return;
  }
  relay->sendTextMessage(QString::fromUtf8(bytes));
}
void Service::commit(const Object &change) {
  if (snapshot.isEmpty())
    return;
  // Every producer, including thread creation, must obey the wire-state bound.
  // Reserve before incrementing the sequence so a refused update is atomic.
  if (change["type"] == "thread.updated")
    ensureThreadSlot(change["thread"].toObject()["id"].toString());
  double seq = snapshot["lastSeq"].toDouble() + 1;
  snapshot["lastSeq"] = seq;
  snapshot["generatedAt"] = double(now());
  auto type = change["type"].toString();
  if (type == "thread.updated") {
    auto threads = snapshot["threads"].toObject();
    auto t = change["thread"].toObject();
    threads[t["id"].toString()] = t;
    snapshot["threads"] = threads;
  }
  if (type == "thread.removed") {
    auto threads = snapshot["threads"].toObject();
    threads.remove(change["threadId"].toString());
    snapshot["threads"] = threads;
  }
  if (type == "runtime.status") {
    auto r = snapshot["runtime"].toObject();
    r["connected"] = change["connected"];
    if (change.contains("kind"))
      r["kind"] = change["kind"];
    snapshot["runtime"] = r;
  }
  send({{"type", "device.event"},
        {"event", Object{{"protocolVersion", 1},
                         {"deviceId", snapshot["deviceId"]},
                         {"epoch", snapshot["epoch"]},
                         {"seq", seq},
                         {"timestamp", snapshot["generatedAt"]},
                         {"change", change}}}});
}
void Service::relayMessage(const Object &message) {
  auto type = message["type"].toString();
  if (type == "device.welcome") {
    applyThreadLimit(message.contains("threadLimit") ? message["threadLimit"] : QJsonValue(DefaultSyncedThreads));
    auto features = message["features"].toArray();
    Array supported;
    if (features.contains("files"))
      supported.append("files");
    if (features.contains("previews"))
      supported.append("previews");
    if (features.contains("preview-assets"))
      supported.append("preview-assets");
    if (features.contains("project-files")) supported.append("project-files");
    if (features.contains("resources")) supported.append("resources");
    send({{"type", "device.capabilities"}, {"features", supported}});
    auto runtime = snapshot["runtime"].toObject(),
         caps = runtime["capabilities"].toObject();
    if (features.contains("attachments"))
      caps["attachments"] = true;
    else
      caps.remove("attachments");
    if(features.contains("project-files")) caps["projectFiles"]=true; else caps.remove("projectFiles");
    runtime["capabilities"] = caps;
    snapshot["runtime"] = runtime;
    send({{"type", "device.snapshot"}, {"snapshot", snapshot}});
    if (features.contains("catalog") && !catalog.isEmpty())
      send({{"type", "device.catalog"}, {"catalog", catalog}});
    log("relay-connected");
    return;
  }
  if (type == "device.settings") {
    applyThreadLimit(message["threadLimit"]);
    return;
  }
  if (type == "resources.request") {
    if (!paused && allowed && !stopping && !QUuid(message["requestId"].toString()).isNull())
      send({{"type", "device.resources"}, {"requestId", message["requestId"]},
            {"resources", resources.sample(rpc ? rpc->processId() : 0)}});
    return;
  }
  if (type == "device.resync") {
    send({{"type", "device.snapshot"}, {"snapshot", snapshot}});
    return;
  }
  if (type == "project.cancel") {
    auto id=message["requestId"].toString();
    if (!QUuid(id).isNull()) {
      if(cancelledProjectRequests.size()>=64)cancelledProjectRequests.erase(cancelledProjectRequests.begin());
      cancelledProjectRequests.insert(id);
      for(int i=commandQueue.size()-1;i>=0;--i)if(commandQueue[i]["requestId"]==id)commandQueue.removeAt(i);
      for (int i = fileReadQueue.size() - 1; i >= 0; --i) if (fileReadQueue[i].message["requestId"] == id) fileReadQueue.removeAt(i);
      QTimer::singleShot(15000,this,[this,id]{cancelledProjectRequests.remove(id);});
    }
    return;
  }
  if (type == "project.request") {
    if (message["query"].toObject()["operation"] == "file") {
      if (!QUuid(message["requestId"].toString()).isNull()) queueFileRead(message);
      return;
    }
    if (!QUuid(message["requestId"].toString()).isNull() && commandQueue.size()<32)commandQueue.append(message);
    return;
  }
  if (type.startsWith("preview.")) {
    preview(message);
    return;
  }
  if (type == "command") {
    auto command = message["command"].toObject();
    if (!validCommand(command) || command["deviceId"] != snapshot["deviceId"]) {
      relay->close(QWebSocketProtocol::CloseCodePolicyViolated,
                   "invalid-command");
      return;
    }
    commandQueue.append(message);
    return;
  }
  if (QStringList{"history.request", "image.request", "file.request"}.contains(
          type)) {
    if (message["requestId"].toString().isEmpty() ||
        message["threadId"].toString().isEmpty())
      throw Error("invalid-request");
    if (type == "file.request") queueFileRead(message);
    else commandQueue.append(message);
    return;
  }
}
void Service::queueFileRead(const Object &message) {
  if (paused || !allowed || stopping || !initialized) return;
  if (fileReadQueue.size() >= 32) {
    // Reuse transport backpressure rather than retaining an unbounded queue.
    if (relay) relay->close(QWebSocketProtocol::CloseCode(1013), "backpressure");
    return;
  }
  FileReadRequest request{message, {}, remoteGeneration};
  request.queued.start();
  fileReadQueue.append(std::move(request));
  if (!fileReadScheduled) {
    fileReadScheduled = true;
    QTimer::singleShot(0, this, &Service::drainFileReads);
  }
}
void Service::drainFileReads() {
  fileReadScheduled = false;
  if (readingFiles) return;
  if (paused || !allowed || stopping || !initialized) { fileReadQueue.clear(); return; }
  {
    QScopedValueRollback<bool> reading(readingFiles, true);
    QElapsedTimer budget; budget.start();
    // File reads neither call the runtime nor mutate its state. This lets them
    // progress inside a nested RPC wait while commands remain serialized.
    for (int count = 0; !fileReadQueue.isEmpty() && count < 2 && budget.elapsed() < 8; ++count) {
      const auto request = fileReadQueue.takeFirst();
      if (request.generation != remoteGeneration || paused || !allowed || stopping) continue;
      const auto queued = request.queued.elapsed();
      fileQueueMs += queued; fileQueueMaxMs = qMax(fileQueueMaxMs, queued);
      QElapsedTimer elapsed; elapsed.start();
      ++depth;
      try { replyFileRead(request.message); }
      catch (...) { if (relay) relay->close(QWebSocketProtocol::CloseCode(1013), "file-read-failed"); }
      --depth;
      ++fileReadCount;
      const auto readMs = elapsed.elapsed();
      fileReadMs += readMs; fileReadMaxMs = qMax(fileReadMaxMs, readMs);
    }
    if (!fileReadQueue.isEmpty() && !fileReadScheduled) {
      fileReadScheduled = true;
      QTimer::singleShot(0, this, &Service::drainFileReads);
    }
  }
  if (!depth && !uiQueue.isEmpty()) submit(uiQueue.takeLast());
}
void Service::replyFileRead(const Object &message) {
  if (message["type"] == "project.request") {
    Object response{{"type", "device.project"}, {"requestId", message["requestId"]}, {"projectId", message["projectId"]}, {"result", QJsonValue::Null}, {"code", QJsonValue::Null}};
    try {
      const auto result = browseProject(message);
      response["result"] = result;
      const auto file = result["file"].toObject();
      if (file.contains("offset")) fileReadBytes += qMin<qint64>(256 * 1024, file["size"].toInteger() - file["offset"].toInteger());
    }
    catch (const Error &e) { response["code"] = QStringList{"project-not-in-catalog", "project-path-invalid", "project-path-not-allowed", "project-directory-unavailable", "project-directory-changed", "project-cancelled", "file-unavailable", "file-too-large", "file-changed", "invalid-file-offset"}.contains(e.code) ? e.code : QString("project-directory-unavailable"); }
    cancelledProjectRequests.remove(message["requestId"].toString());
    send(response);
    return;
  }
  const auto id = message["threadId"].toString();
  Object response{{"type", "device.file"}, {"requestId", message["requestId"]}, {"threadId", id}, {"path", message["path"]}, {"file", QJsonValue::Null}, {"code", QJsonValue::Null}};
  try {
    bool member = false;
    for (const auto &entry : catalog["threads"].toArray()) if (entry.toObject()["id"] == id) member = true;
    if (!member) throw Error("file-not-in-thread");
    const auto file = readFile(message);
    response["file"] = file;
    if (file.contains("offset")) fileReadBytes += qMin<qint64>(256 * 1024, file["size"].toInteger() - file["offset"].toInteger());
  } catch (const Error &e) {
    response["code"] = QStringList{"file-not-in-thread", "file-too-large", "file-changed", "invalid-file-offset"}.contains(e.code) ? e.code : QString("file-unavailable");
  }
  send(response);
}
void Service::processCommand(const Object &command) {
  Object result;
  auto key =
      QString::fromUtf8(json(Array{command["deviceId"], command["commandId"]}));
  auto digest = hash(json(command));
  auto lookup =
      sql(journal, "SELECT hash,state,result FROM native_commands WHERE key=?",
          {key});
  if (lookup.next()) {
    if (lookup.value(0).toString() != digest)
      result = {{"status", "failed"}, {"code", "command-id-reused"}};
    else if (!lookup.value(2).isNull())
      result = parse(lookup.value(2).toByteArray()).toObject();
    else
      result = {{"status", "unknown"}, {"code", "agent-outcome-unconfirmed"}};
  }
  if (result.isEmpty()) {
    auto previous =
        sql(journal, "SELECT result FROM commands WHERE key=?", {key});
    if (previous.next())
      result = {{"status", "unknown"}, {"code", "agent-outcome-unconfirmed"}};
  }
  if (result.isEmpty()) {
    if (!journal.transaction())
      throw Error("journal-write-failed");
    try {
      sql(journal,
          "INSERT INTO native_commands(key,hash,state) VALUES(?,?,'pending')",
          {key, digest});
      // Reserve IDs in the old journal too, so rolling back cannot replay a
      // native command.
      sql(journal, "INSERT INTO commands(key,hash,state) VALUES(?,?,'pending')",
          {key, "native:" + digest});
      if (!journal.commit())
        throw Error("journal-write-failed");
    } catch (...) {
      journal.rollback();
      throw;
    }
    try {
      if (command["expectedEpoch"] != snapshot["epoch"])
        throw Error("stale-device-epoch");
      if (now() >= command["expiresAt"].toDouble())
        throw Error("command-expired");
      auto value = execute(command);
      result = {{"status", "succeeded"},
                {"code", value.contains("acknowledgedByDesktop")
                             ? "desktop-acknowledged"
                             : "app-server-acknowledged"},
                {"result", value}};
    } catch (const Error &e) {
      result = {{"status", e.uncertain ? "unknown" : "failed"},
                {"code", e.code.left(100)}};
    } catch (...) {
      result = {{"status", "unknown"}, {"code", "agent-execution-unconfirmed"}};
    }
    result["commandId"] = command["commandId"];
    result["deviceId"] = command["deviceId"];
    sql(journal, "UPDATE native_commands SET state=?,result=? WHERE key=?",
        {result["status"].toString(), json(result), key});
    sql(journal, "UPDATE commands SET state=?,result=? WHERE key=?",
        {result["status"].toString(), json(result), key});
  }
  result["commandId"] = command["commandId"];
  result["deviceId"] = command["deviceId"];
  send({{"type", "command.result"}, {"result", result}});
}
void Service::tick() {
  if (depth || stopping || !initialized)
    return;
  ++depth;
  try {
    if (!commandQueue.isEmpty() && !paused && allowed) {
      auto message = commandQueue.takeFirst();
      auto type = message["type"].toString();
      auto id = message["threadId"].toString();
      bool member = false;
      for (const auto &t : catalog["threads"].toArray())
        if (t.toObject()["id"] == id)
          member = true;
      if (type == "command")
        processCommand(message["command"].toObject());
      else if (type == "project.request") {
        Object response{{"type","device.project"},{"requestId",message["requestId"]},{"projectId",message["projectId"]},{"result",QJsonValue::Null},{"code",QJsonValue::Null}};
        try { response["result"]=browseProject(message); }
        catch(const Error &e) { response["code"]=QStringList{"project-not-in-catalog","project-path-invalid","project-path-not-allowed","project-directory-unavailable","project-directory-changed","project-search-expired","project-cancelled","file-unavailable","file-too-large","file-changed","invalid-file-offset"}.contains(e.code)?e.code:QString("project-directory-unavailable"); }
        cancelledProjectRequests.remove(message["requestId"].toString());
        send(response);
      }
      else if (type == "history.request") {
        Object response{{"type", "device.history"},
                        {"requestId", message["requestId"]},
                        {"threadId", id},
                        {"page", QJsonValue::Null},
                        {"code", QJsonValue::Null}};
        try {
          if (!member)
            throw Error("thread-not-in-catalog");
          response["page"] = history(id, message["cursor"]);
        } catch (const Error &e) {
          response["code"] = e.code == "thread-not-in-catalog"
                                 ? e.code
                                 : "history-unavailable";
        }
        send(response);
      } else if (type == "image.request") {
        Object response{{"type", "device.image"},
                        {"requestId", message["requestId"]},
                        {"threadId", id},
                        {"imageId", message["imageId"]},
                        {"image", QJsonValue::Null}};
        if (member)
          try {
            response["image"] = readImage(id, message["imageId"].toString());
          } catch (...) {
          }
        send(response);
      } else if (type == "file.request") {
        replyFileRead(message);
      }
    }
    if (!snapshot.isEmpty()) {
      if (!catalog.isEmpty() && now() - lastProjectUsage >= 5000) {
        lastProjectUsage = now();
        try {
          refreshProjectUsage();
        } catch (...) {
          log("project-usage-unavailable");
        }
      }
      trimThreadPreviews(threadLimit);
      if (!paused && allowed && !relay && now() >= lastRetry)
        connectRelay();
      if (relay && relay->state() == QAbstractSocket::ConnectedState &&
          now() - lastPing > 15000) {
        lastPing = now();
        if (now() - lastPong > 45000)
          relay->abort();
        else
          relay->ping();
      }
      if (now() - lastScan >= 15000) {
        lastScan = now();
        if (settings["runtime"] != "headless" && !desktop->connected)
          try {
            desktop->open(settings);
          } catch (...) {
          }
        if (rpc && !active())
          try {
            refresh(false);
          } catch (...) {
          }
        for (const auto &t : snapshot["threads"].toObject())
          backgroundThreads.insert(t.toObject()["id"].toString());
      }
      if (now() - lastCatalog >= 60000) {
        lastCatalog = now();
        try {
          refreshCatalog();
        } catch (...) {
          log("catalog-refresh-failed");
        }
      }
      if (!dirtyThreads.isEmpty() || !backgroundThreads.isEmpty()) {
        // Give push changes priority without starving child metadata while a
        // long reply continuously produces patches.
        const bool background = !backgroundThreads.isEmpty() &&
            (dirtyThreads.isEmpty() || foregroundRefreshes >= 3);
        const auto id = background ? *backgroundThreads.begin()
                                   : dirtyThreads.first();
        const bool changed = dirtyThreads.removeAll(id) > 0;
        backgroundThreads.remove(id);
        foregroundRefreshes = background ? 0 : qMin(3, foregroundRefreshes + 1);
        try {
          watch(id, false, background && !changed);
        } catch (...) {
        }
      }
      if (now() - lastRelease >= 5000) {
        lastRelease = now();
        try {
          if (refreshRequested)
            refresh(true);
          else
            release(false);
        } catch (...) {
        }
      }
      if (!paused && allowed && snapshottingProject.isEmpty())
        drainQueues();
      if (!paused && allowed && now() - lastProjectTransferPoll >= 5000) {
        lastProjectTransferPoll = now();
        try { pollProjectTransfers(); } catch (...) {}
      }
      if (now() - lastStatus >= 2000)
        status();
    }
  } catch (const Error &e) {
    log(e.code);
  } catch (...) {
    log("native-background-operation-failed");
  }
  --depth;
  if (!uiQueue.isEmpty())
    submit(uiQueue.takeFirst());
}
} // namespace Native
