// The ways out: Back, signals, a crash, a PC that vanishes.
import assert from "node:assert/strict";
import { spawnSync } from "node:child_process";
import { existsSync, readFileSync } from "node:fs";
import { join } from "node:path";
import { setTimeout as sleep } from "node:timers/promises";
import { linuxC } from "../../../host/testing.ts";
import { back, BIN, build, child, close, frame, gone, HIDE, key, LIB, log, open, Pc, ready, ROOT, RUN, status, u32, uiIsBack, until } from "./rig.ts";

const { afterEach, before, beforeEach, test } = linuxC;
before(build); beforeEach(open); afterEach(close);

test("a PC that vanishes without a word is dropped after 5 s", async () => {
  await ready();
  const pc = await Pc.ready(), t = Date.now();
  await until("it was not dropped", () => pc.closed, 7000);
  assert.ok(Date.now() - t > 4500);
  assert.match(log(), /it went silent/);
});

for (const [when, act] of [
  ["while waiting", async () => { await ready(); }],
  ["while the PC sends", async () => { await ready(); const pc = await Pc.ready(); pc.send(frame(1, true), u32(5000), Buffer.alloc(10)); await sleep(50); }],
  ["with the decoder stuck", async () => { await ready("stuck"); const pc = await Pc.ready(); for (let i = 1; i < 40; i++) pc.send(frame(i, i % 5 === 1)); await sleep(100); }],
] as const) test(`Back leaves ${when}, and DJI's UI comes back`, async () => {
  await act();
  const t = Date.now();
  back();
  assert.equal(await gone(), 0);
  assert.ok(Date.now() - t < 1000, `${Date.now() - t} ms`);
  assert.equal(existsSync(HIDE), false);
  assert.match(status(), /^tone=grey\nvalue=Idle\ndetail=last time: \d+ frames shown, \d+ errors\n$/);
});

test("only Back pressed here leaves: not another key, nor Back released without a press", async () => {
  await ready();
  key(158, 0); key(28, 1); key(28, 0); key(158, 1); key(158, 2);
  await sleep(300);
  assert.equal(child!.exitCode, null);
  key(158, 0);
  assert.equal(await gone(), 0);
});

test("SIGTERM leaves cleanly; killed or crashed, the lease drops by itself", async () => {
  await ready();
  child!.kill("SIGTERM");
  assert.equal(await gone(), 0);
  assert.equal(existsSync(HIDE), false);
  await ready();
  child!.kill("SIGKILL");
  await gone();
  assert.ok(uiIsBack());
  await ready("crash");
  const pc = await Pc.ready();
  for (let i = 1; i < 8; i++) { pc.send(frame(i, i === 1)); await sleep(10); }
  assert.equal(await gone(), "SIGSEGV");
  assert.ok(uiIsBack());
  assert.match(log(), /crashed: signal 11/);
});

test("only one at a time, and the previous run's log is kept", async () => {
  await ready();
  const first = child!, before = log();
  assert.equal(spawnSync(BIN, [], { env: { ...process.env, LD_LIBRARY_PATH: LIB, TG_RUN_DIR: RUN, TG_RUN_ROOT: ROOT } }).status, 1);
  assert.equal(first.exitCode, null);
  assert.equal(log(), before);
  back(); await gone();
  await ready();
  assert.match(readFileSync(join(RUN, "pc_sim.log.1"), "utf8"), new RegExp(`pid ${first.pid}[^]*Back[^]*bye \\(0\\)`));
});
