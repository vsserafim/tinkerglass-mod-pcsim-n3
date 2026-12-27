// The PC Sim protocol and the path of the video.
import assert from "node:assert/strict";
import { readFileSync } from "node:fs";
import { setTimeout as sleep } from "node:timers/promises";
import { linuxC } from "../../../host/testing.ts";
import { build, child, close, fromPc, frame, hello, HIDE, log, open, Pc, ready, seen, status, u32, uiIsBack, until, WAITING } from "./rig.ts";

const { afterEach, before, beforeEach, test } = linuxC;
before(build); beforeEach(open); afterEach(close);

test("the waiting screen goes through the decoder and shows with DJI's UI hidden", async () => {
  await ready();
  await until("the waiting screen did not show", () => seen().length > 0);
  assert.deepEqual(seen()[0], [WAITING.length, WAITING.at(-1)]);
  assert.match(readFileSync(HIDE, "utf8"), new RegExp(`^${child!.pid} alpha=0 +\\n$`));
  assert.equal(uiIsBack(), false, "the lease is held");
  assert.match(status(), new RegExp(`^pid=${child!.pid}\\nstart=\\d+\\ntone=blue\\n`));
  assert.match(log(), /first picture after \d+ us: format 2, 1920x1080, stride 2048, chroma at 2211840/);
});

test("every frame of the PC shows, in order, and the waiting screen is back when it leaves", async () => {
  await ready();
  const pc = await Pc.ready();
  await until("the page does not say it shows the PC", () => /tone=green\nvalue=Showing the PC\ndetail=1920x1080 at 60 fps/.test(status()));
  const sent = Array.from({ length: 60 }, (_, i) => i + 1);
  for (const i of sent) { pc.send(frame(i, i % 20 === 1)); await sleep(8); }
  pc.send(u32(0));
  await until("a frame is missing", () => fromPc().length === 60);
  assert.deepEqual(fromPc(), sent);
  pc.s.end();
  await until("the waiting screen did not come back", () => seen().at(-1)![0] === WAITING.length && status().includes("Waiting for the PC"));
  assert.match(log(), /the end: .* received 60, .* lost 0, errors 0/);
});

test("a frame that arrives in pieces is the same frame", async () => {
  await ready();
  const pc = await Pc.ready(), all = Buffer.concat([frame(1, true), frame(2)]);
  for (let i = 0; i < all.length; i += 701) { pc.send(all.subarray(i, i + 701)); await sleep(3); }
  await until("they did not show", () => fromPc().length === 2);
  assert.deepEqual(fromPc(), [1, 2]);
});

test("nothing shows before the first IDR", async () => {
  await ready();
  const pc = await Pc.ready();
  for (const f of [frame(1), frame(2), frame(3, true), frame(4)]) { pc.send(f); await sleep(8); }
  await until("they did not show", () => fromPc().length === 2);
  assert.deepEqual(fromPc(), [3, 4]);
});

test("a frame that is too large is lost alone, and the picture is back at the next IDR", async () => {
  await ready();
  const pc = await Pc.ready();
  pc.send(frame(1, true)); await sleep(20);
  pc.send(frame(2, false, 3 * 1024 * 1024 + 5)); await sleep(50);
  for (const f of [frame(3), frame(4, true), frame(5)]) { pc.send(f); await sleep(8); }
  await until("it did not come back", () => fromPc().length === 3);
  assert.deepEqual(fromPc(), [1, 4, 5]);
  assert.equal(pc.closed, false);
});

test("an absurd size ends the connection, and the next one works", async () => {
  await ready();
  const pc = await Pc.ready();
  pc.send(u32(0xffffffff), Buffer.alloc(100));
  await until("it did not end", () => pc.closed);
  const again = await Pc.ready();
  again.send(frame(7, true));
  await until("the second one did not show", () => fromPc().includes(7));
});

test("a wrong greeting gets no R", async () => {
  await ready();
  for (const [first, why] of [[hello("GET "), "it does not speak PC Sim"], [hello("VMS2", 1280, 720), "wrong picture size"]] as const) {
    const pc = await Pc.open(first);
    await until("it did not end", () => pc.closed);
    assert.equal(pc.got.length, 0);
    await until("it did not say why", () => log().includes(why));
  }
  await Pc.ready();
});

test("VMS3 gets statistics every second; VMS2, only the R", async () => {
  await ready();
  const pc = await Pc.ready("VMS3");
  for (let i = 0; i < 40; i++) { pc.send(frame(i + 1, i === 0)); await sleep(60); }
  const lines = pc.got.toString("latin1", 1).trim().split("\n");
  assert.equal(lines.length, 2);
  const [t, frames, bytes, shown, lost] = /^VHUD (\d+) (\d+) (\d+) (\d+) (\d+) !$/.exec(lines[1])!.slice(1).map(Number);
  assert.ok(t >= 2000 && t < 2400 && frames > 20 && bytes === frames * 3000 && lost === 0, lines[1]);
  assert.ok(shown >= frames - 3 && shown <= frames, lines[1]);
  const old = await Pc.ready("VMS2");
  for (let i = 0; i < 20; i++) { old.send(frame(i + 1, i === 0)); await sleep(60); }
  assert.equal(old.got.toString("latin1"), "R");
});

test("a new connection takes over from the old one at once", async () => {
  await ready();
  const first = await Pc.ready(), t = Date.now(), second = await Pc.ready();
  assert.ok(Date.now() - t < 1000);
  await until("the old one stayed", () => first.closed);
  second.send(frame(9, true));
  await until("the new one did not show", () => fromPc().includes(9));
});

test("a slow display does not add delay: the newest frame stays", async () => {
  await ready("", { FAKE_HZ: "20" });
  const pc = await Pc.ready();
  for (let i = 1; i <= 100; i++) { pc.send(frame(i, i === 1)); await sleep(5); }
  await until("the last one did not show", () => fromPc().at(-1) === 100, 1000);
  const f = fromPc();
  assert.ok(f.length < 40, `${f.length}`);
  assert.deepEqual(f, [...f].sort((a, b) => a - b));
  assert.match(log(), /the display shows every frame in line: at most 2 with it/);
});

test("twice the frames the display shows: always the newest, at an even pace", async () => {
  await ready("newest");
  const pc = await Pc.ready();
  for (let i = 1; i <= 120; i++) { pc.send(frame(i, i === 1)); await sleep(8); }
  await until("it stopped halfway", () => fromPc().at(-1)! >= 119);
  const f = fromPc(), steps = f.slice(1).map((x, i) => x - f[i]);
  assert.ok(f.length >= 59, `${f.length}`);
  assert.deepEqual(steps.filter((x) => x !== 2), []);
  assert.doesNotMatch(log(), /in line/);
});

test("the log tells the panel's rate, and does without it", async () => {
  await ready();
  assert.match(log(), /the panel runs at 60\.00 Hz: 148500 kHz, columns 1920 2008 2052 2200, rows 1080 1084 1089 1125/);
  await close(); open();
  await ready("untimed");
  assert.match(log(), /the panel does not tell its rate/);
});

test("frames the display throws away go back to the decoder", async () => {
  await ready("drop");
  const pc = await Pc.ready();
  for (let i = 1; i <= 200; i++) { pc.send(frame(i, i === 1)); await sleep(5); }
  await until("it stopped halfway", () => fromPc().at(-1)! >= 199);
  assert.doesNotMatch(log(), /stopped taking/);
});
