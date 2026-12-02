import { randomUUID } from "node:crypto";
import { mkdtemp, rm } from "node:fs/promises";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { expect, it } from "vitest";
import { createRelay, RelayStore, hash } from "./go-relay.js";
import { testAccount } from "./account-helpers.js";
import { WsPeer } from "./helpers.js";
import { MAX_IDLE_TIMEOUT_MINUTES, NEVER_EXPIRES_AT } from "../packages/shared/src/session-policy.js";

it("restricts idle policy to admins and renews only browser activity", async () => {
  const store = await RelayStore.open(),
    admin = await testAccount(store, "admin", "admin"),
    user = await testAccount(store);
  const device = await store.registerAgent(user.id, randomUUID(), "PC", "darwin"),
    agent = await store.createSession(user.id, device);
  const app = await createRelay({ store });
  try {
    const path = "/v1/admin/auth-settings";
    expect((await app.inject({ url: path })).statusCode).toBe(401);
    expect((await app.inject({ url: path, headers: user.headers })).statusCode).toBe(403);
    for (const idleTimeoutMinutes of [-1, 1.5, MAX_IDLE_TIMEOUT_MINUTES + 1, "60", null, true])
      expect(
        (
          await app.inject({
            method: "PUT",
            url: path,
            headers: admin.headers,
            payload: { idleTimeoutMinutes },
          })
        ).statusCode,
      ).toBe(400);
    expect(
      (
        await app.inject({
          method: "PUT",
          url: path,
          headers: admin.headers,
          payload: { idleTimeoutMinutes: 2 },
        })
      ).json(),
    ).toEqual({ idleTimeoutMinutes: 2, agentSessionDays: 7 });
    const fresh = await store.createSession(user.id);
    const lastActive = Date.now() - 90000;
    await store.query("UPDATE sessions SET last_active_at=$2,expires_at=$3 WHERE hash=$1", [
      hash(fresh.session),
      lastActive,
      Date.now() + 30000,
    ]);
    const renewed = await app.inject({
      method: "POST",
      url: "/v1/auth/active",
      headers: { authorization: `Bearer ${fresh.session}` },
    });
    expect(renewed.json().idleTimeoutMinutes).toBe(2);
    // Compare the server's own timestamps; Node and Go wall clocks can differ
    // by a millisecond on Windows even within the same request.
    const { rows: [stored] } = await store.query("SELECT last_active_at,expires_at FROM sessions WHERE hash=$1", [hash(fresh.session)]);
    expect(Number(stored!.last_active_at)).toBeGreaterThan(lastActive);
    expect(renewed.json().expiresAt).toBe(Number(stored!.last_active_at) + 120000);
    expect(Number(stored!.expires_at)).toBe(renewed.json().expiresAt);
    await store.query("UPDATE sessions SET expires_at=$2 WHERE hash=$1", [
      hash(user.session),
      Date.now() - 1,
    ]);
    expect((await app.inject({ url: "/v1/me", headers: user.headers })).statusCode).toBe(401);
    expect(
      (await app.inject({ url: "/v1/me", headers: { authorization: `Bearer ${fresh.session}` } }))
        .statusCode,
    ).toBe(200);
    expect((await store.sessionPrincipal(agent.session, device))!.expiresAt).toBe(agent.expiresAt);
    expect(
      await store.touchSession((await store.sessionPrincipal(agent.session, device))!.sessionHash!),
    ).toBeNull();
  } finally {
    await app.close();
  }
});

it("closes idle sockets even when transport pongs continue", async () => {
  const store = await RelayStore.open(),
    account = await testAccount(store),
    session = await store.createSession(account.id);
  const ticket = await store.ticket((await store.sessionPrincipal(session.session))!);
  const app = await createRelay({ store, heartbeatMs: 20 });
  let peer: WsPeer | undefined;
  try {
    const base = await app.listen();
    peer = await WsPeer.open(base.replace("http:", "ws:") + "/v1/ws/client");
    peer.send({ type: "client.authenticate", ticket: ticket.ticket });
    await peer.wait((m) => m.type === "client.authenticated");
    peer.socket.pong();
    expect((await store.sessionPrincipal(session.session))!.expiresAt).toBe(session.expiresAt);
    await store.query("UPDATE sessions SET expires_at=$2 WHERE hash=$1", [
      hash(session.session),
      Date.now() - 1,
    ]);
    expect(await peer.closed).toBe(4003);
  } finally {
    peer?.socket.terminate();
    await app.close();
  }
});
it("applies longer and permanent policies without reviving expired logins", async () => {
  const dir = await mkdtemp(join(tmpdir(), "go-session-policy-"));
  const day = 24 * 60 * 60 * 1000;
  let store: RelayStore | undefined;
  try {
    store = await RelayStore.open(undefined, dir);
    const user = await testAccount(store);
    const admin = await testAccount(store, "admin", "admin");
    const expired = await store.createSession(user.id);
    await store.query("UPDATE sessions SET expires_at=$2 WHERE hash=$1", [
      hash(expired.session),
      Date.now() - 1,
    ]);
    const lastActive = Date.now() - 45 * day;
    await store.query("UPDATE sessions SET last_active_at=$2 WHERE hash=$1", [hash(user.session), lastActive]);
    const longer = 90 * 24 * 60;
    expect(await store.setAuthSettings({ idleTimeoutMinutes: longer })).toEqual({ idleTimeoutMinutes: longer, agentSessionDays: 7 });
    expect((await store.sessionPrincipal(user.session))?.expiresAt).toBe(lastActive + 90 * day);
    expect(await store.sessionPrincipal(expired.session)).toBeNull();

    await store.setAuthSettings({ idleTimeoutMinutes: 0 });
    expect((await store.sessionPrincipal(user.session))?.expiresAt).toBe(NEVER_EXPIRES_AT);
    expect((await store.sessionPrincipal(admin.session))?.expiresAt).toBe(NEVER_EXPIRES_AT);
    expect((await store.createSession(user.id)).expiresAt).toBe(NEVER_EXPIRES_AT);
    expect(await store.touchSession(hash(admin.session))).toEqual({ idleTimeoutMinutes: 0, expiresAt: NEVER_EXPIRES_AT });
    expect(await store.sessionPrincipal(expired.session)).toBeNull();
    await store.close();
    store = await RelayStore.open(undefined, dir);
    expect(await store.authSettings()).toEqual({ idleTimeoutMinutes: 0, agentSessionDays: 7 });
    expect((await store.sessionPrincipal(user.session))?.expiresAt).toBe(NEVER_EXPIRES_AT);
    await store.setAuthSettings({ idleTimeoutMinutes: 1440 });
    expect(await store.sessionPrincipal(user.session)).toBeNull();
    expect((await store.sessionPrincipal(admin.session))!.expiresAt).toBeLessThanOrEqual(Date.now() + day + 100);
    await store.setAuthSettings({ idleTimeoutMinutes: 0 });
    expect(await store.sessionPrincipal(user.session)).toBeNull();
  } finally {
    await store?.close();
    await rm(dir, { recursive: true, force: true });
  }
});
