// What can fail at the start: DJI's UI comes back and the mod's page says why.
import assert from "node:assert/strict";
import { spawn } from "node:child_process";
import { existsSync, readFileSync } from "node:fs";
import { createServer } from "node:net";
import { linuxC } from "../../../host/testing.ts";
import { back, build, child, close, findKeys, gone, HIDE, log, loseKeys, muteUi, open, PORT, ready, start, status, uiIsBack, until } from "./rig.ts";

const { afterEach, before, beforeEach, test } = linuxC;
before(build); beforeEach(open); afterEach(close);

test("a video plane that is busy for a moment is waited for, and so is a slow decoder", async () => {
  await ready("busy");
  back(); await gone();
  await ready("lazy");
});

for (const [fail, why, ms] of [
  ["vdec", /\/dev\/vdec0 refused: -1001 \(No such file or directory\)/, 3000],
  ["plane", /the video plane is in use: -1005/, 8000],
  ["mute", /the decoder gave no picture in 3 s \(0 errors\)/, 6000],
] as const) test(`failure "${fail}": gives DJI's UI back and leaves the reason on the page`, async () => {
  start(fail);
  assert.equal(await gone(ms), 1);
  assert.equal(existsSync(HIDE), false);
  assert.match(status(), /^tone=red\nvalue=Did not start\ndetail=/);
  assert.match(status(), why);
  assert.match(log(), why);
});

test("without the button, the port or core.display it does not start", async () => {
  loseKeys();
  start();
  assert.equal(await gone(), 1);
  assert.match(status(), /detail=no Back button: No such file/);
  findKeys();

  const other = createServer().listen(PORT, "0.0.0.0");
  await new Promise((r) => other.once("listening", r));
  start();
  assert.equal(await gone(), 1);
  assert.match(status(), /detail=port 9153: Address already in use/);
  other.close();

  muteUi();
  start();
  assert.equal(await gone(), 1);
  assert.match(status(), /detail=the goggles' UI did not hide/);
  assert.equal(existsSync(HIDE), false);
});

test("a lease held by another app is waited for, not taken", async () => {
  const holder = spawn("flock", [HIDE, "sleep", "0.6"]);
  await until("nobody holds it", () => existsSync(HIDE) && !uiIsBack());
  await ready();
  assert.match(readFileSync(HIDE, "utf8"), new RegExp(`^${child!.pid} `));
  holder.kill();
});
