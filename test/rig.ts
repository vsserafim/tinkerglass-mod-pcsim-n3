// The test rig: the real program against fake goggles. DJI's HAL is goggles.c, the Back button is a FIFO, and core.display,
// which hides DJI's UI, is played here. The PC is a client of the protocol of Visor's PC Sim.
import assert from "node:assert/strict";
import { execFileSync, spawn, spawnSync, type ChildProcess } from "node:child_process";
import { closeSync, existsSync, mkdirSync, openSync, readFileSync, rmSync, symlinkSync, writeFileSync, writeSync } from "node:fs";
import { connect, type Socket } from "node:net";
import { dirname, join, resolve } from "node:path";
import { setTimeout as sleep } from "node:timers/promises";
import { fileURLToPath } from "node:url";
import { tmpDir } from "../../../host/leftovers.ts";

const HERE = dirname(fileURLToPath(import.meta.url));
const TMP = tmpDir("pc-sim-");
export const ROOT = join(TMP, "run"), RUN = join(ROOT, "serafim_pc_sim");
const DISPLAY = join(ROOT, "display");
export const HIDE = join(DISPLAY, "gui_hide");
const HIDDEN = join(DISPLAY, "gui_hidden"), KEYS = join(TMP, "keys"), SEEN = join(TMP, "seen");
export const BIN = join(TMP, "pc_sim"), LIB = join(TMP, "lib"), PORT = 9153;
export const WAITING = Buffer.from(readFileSync(resolve(HERE, "../waiting_h264.h"), "utf8").split("{")[1].split("}")[0]
  .split(",").map((x) => x.trim()).filter(Boolean).map(Number));

export let child: ChildProcess | undefined;
let keys = -1, ui: NodeJS.Timeout | undefined, uiAnswers = true;

export function build(): void {
  mkdirSync(LIB);
  const flags = ["-O1", "-g", "-Wall", "-Wextra", "-Werror", "-std=gnu11", "-pthread", ...(process.env.PC_SIM_CFLAGS ?? "").split(" ").filter(Boolean)];
  execFileSync("cc", [...flags, `-DKEYS_DEV="${KEYS}"`, "-DPLANE_WAIT_MS=2000", "-I", resolve(HERE, "../../../device/sdk"), "-Wl,--export-dynamic",
    "-o", BIN, resolve(HERE, "../pc_sim.c"), resolve(HERE, "../video.c"), "-ldl"]);
  execFileSync("cc", [...flags, "-shared", "-fPIC", "-o", join(LIB, "libduml_hal.so"), join(HERE, "goggles.c")]);
  symlinkSync("libduml_hal.so", join(LIB, "libduml_vcodec.so"));
}
export function open(): void {
  for (const d of [RUN, DISPLAY]) { rmSync(d, { recursive: true, force: true }); mkdirSync(d, { recursive: true }); }
  rmSync(KEYS, { force: true }); rmSync(SEEN, { force: true });
  findKeys();
  uiAnswers = true;
  // core.display: hides the UI while the lease exists and is held
  ui = setInterval(() => {
    if (!uiAnswers) return;
    if (existsSync(HIDE) && /alpha=0 *\n$/.test(readFileSync(HIDE, "utf8"))) writeFileSync(HIDDEN, "alpha=0\n");
    else rmSync(HIDDEN, { force: true });
  }, 10);
}
export async function close(): Promise<void> {
  if (child && child.exitCode === null && child.signalCode === null) { child.kill("SIGKILL"); await gone(); }
  clearInterval(ui); closeSync(keys);
}
/** core.display stops answering. */
export const muteUi = () => { uiAnswers = false; };
/** The goggles without the button, and with it back. */
export const loseKeys = () => { rmSync(KEYS); closeSync(keys); };
export const findKeys = () => { execFileSync("mkfifo", [KEYS]); keys = openSync(KEYS, "r+"); };

export const log = () => existsSync(join(RUN, "pc_sim.log")) ? readFileSync(join(RUN, "pc_sim.log"), "utf8") : "";
export const status = () => existsSync(join(RUN, "status")) ? readFileSync(join(RUN, "status"), "utf8") : "";
export const seen = () => existsSync(SEEN) ? readFileSync(SEEN, "utf8").trim().split("\n").filter(Boolean).map((l) => l.split(" ").slice(1).map(Number)) : [];
/** Only the PC's: a test frame does not have the size of the waiting screen. */
export const fromPc = () => seen().filter(([n]) => n !== WAITING.length).map(([, last]) => last);
export async function until(what: string, ok: () => boolean, ms = 5000): Promise<void> {
  for (const end = Date.now() + ms; Date.now() < end; await sleep(5)) if (ok()) return;
  assert.fail(`${what}\n--- log\n${log()}--- status\n${status()}`);
}
let stderr = "";
export function start(fail = "", env: Record<string, string> = {}): void {
  stderr = "";
  child = spawn(BIN, [], { env: { ...process.env, LD_LIBRARY_PATH: LIB, TG_RUN_DIR: RUN, TG_RUN_ROOT: ROOT, FAKE_LOG: SEEN, FAKE_FAIL: fail, ...env }, stdio: ["ignore", "ignore", "pipe"] });
  child.stderr!.on("data", (d) => { stderr += d; });
}
export async function gone(ms = 5000): Promise<number | string | null> {
  const c = child!;
  await until(`the program did not leave ${stderr}`, () => c.exitCode !== null || c.signalCode !== null, ms);
  return c.exitCode ?? c.signalCode;
}
export async function ready(fail = "", env: Record<string, string> = {}): Promise<void> {
  start(fail, env);
  await until("it is not waiting for the PC", () => status().startsWith(`pid=${child!.pid}\n`) && status().includes("value=Waiting for the PC"), 9000);
}
/** A key as the kernel delivers it: a 64-bit struct input_event. */
export function key(code: number, value: number): void {
  const e = Buffer.alloc(24);
  e.writeUInt16LE(1, 16); e.writeUInt16LE(code, 18); e.writeInt32LE(value, 20);
  writeSync(keys, e);
}
export const back = () => { key(158, 1); key(158, 0); };
/** Nobody holds the lease any more: flock(1) can take it. */
export const uiIsBack = () => !existsSync(HIDE) || spawnSync("flock", ["-n", HIDE, "true"]).status === 0;

export function hello(magic = "VMS2", w = 1920, h = 1080, fps = 60): Buffer {
  const b = Buffer.alloc(16);
  b.write(magic, "latin1"); b.writeUInt32LE(w, 4); b.writeUInt32LE(h, 8); b.writeUInt32LE(fps, 12);
  return b;
}
export const u32 = (n: number) => { const b = Buffer.alloc(4); b.writeUInt32LE(n); return b; };
/** A frame with an AUD; `last` tells which one it is on the fake display. */
export function frame(last: number, idr = false, size = 3000): Buffer {
  const head = Buffer.from([0, 0, 0, 1, 9, 0x10, ...(idr ? [0, 0, 0, 1, 0x67, 0x64, 0, 0, 0, 1, 0x68, 0xee] : []), 0, 0, 1, idr ? 0x65 : 0x41]);
  const au = Buffer.alloc(size, 0xaa);
  head.copy(au); au[size - 1] = last;
  return Buffer.concat([u32(size), au]);
}
export class Pc {
  got = Buffer.alloc(0); closed = false;
  private constructor(readonly s: Socket) {
    s.on("data", (d) => { this.got = Buffer.concat([this.got, d]); });
    s.on("close", () => { this.closed = true; }); s.on("error", () => { this.closed = true; });
  }
  static async open(first?: Buffer): Promise<Pc> {
    const pc = new Pc(connect({ host: "127.0.0.1", port: PORT, noDelay: true }));
    if (first) pc.s.write(first);
    return pc;
  }
  static async ready(magic = "VMS2"): Promise<Pc> {
    const pc = await Pc.open(hello(magic));
    await until("the goggles did not answer R", () => pc.got.length > 0);
    assert.equal(pc.got.toString("latin1", 0, 1), "R");
    return pc;
  }
  send(...b: Buffer[]): void { this.s.write(Buffer.concat(b)); }
}
