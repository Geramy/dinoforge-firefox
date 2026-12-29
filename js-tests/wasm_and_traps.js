// WebAssembly + Wasm SIMD + Wasm Trap Handling (OOB, unreachable, div0) test suite.
// Exercises FaultHandlerRegister (syscall 28) on DinoForgeOS for both aarch64 & x86_64.
"use strict";

function assert(cond, msg) {
  if (!cond) {
    throw new Error("ASSERTION FAILED: " + msg);
  }
}

function assertThrowsRuntimeError(fn, label) {
  let threw = false;
  try {
    fn();
  } catch (e) {
    threw = true;
    assert(
      e instanceof WebAssembly.RuntimeError,
      label + " threw non-RuntimeError: " + e
    );
  }
  assert(threw, label + " did NOT trap!");
}

// Helper to build minimal valid Wasm binary sections
function u32leb(n) {
  const out = [];
  do {
    let b = n & 0x7f;
    n >>>= 7;
    if (n !== 0) b |= 0x80;
    out.push(b);
  } while (n !== 0);
  return out;
}

function section(id, payload) {
  return [id, ...u32leb(payload.length), ...payload];
}

function buildWasm(bytes) {
  return new Uint8Array([0x00, 0x61, 0x73, 0x6d, 0x01, 0x00, 0x00, 0x00, ...bytes]);
}

// Module 1: add, div(a, b), trap_unreachable(), memory(1 page = 65536B), load32(addr), store32(addr, val)
// Types:
//   0: (i32, i32) -> i32
//   1: () -> ()
//   2: (i32) -> i32
//   3: (i32, i32) -> ()
const typeSec = section(1, [
  4,
  0x60, 2, 0x7f, 0x7f, 1, 0x7f, // type 0
  0x60, 0, 0,                   // type 1
  0x60, 1, 0x7f, 1, 0x7f,       // type 2
  0x60, 2, 0x7f, 0x7f, 0,       // type 3
]);

const funcSec = section(3, [
  5,
  0, // func 0: add
  0, // func 1: div
  1, // func 2: trap_unreachable
  2, // func 3: load32
  3, // func 4: store32
]);

// Memory: min 1 page (64 KiB), max 4 pages
const memSec = section(5, [1, 0x01, 1, 4]);

function strBytes(s) {
  const b = [];
  for (let i = 0; i < s.length; i++) b.push(s.charCodeAt(i));
  return [b.length, ...b];
}

const exportSec = section(7, [
  6,
  ...strBytes("add"), 0x00, 0,
  ...strBytes("div"), 0x00, 1,
  ...strBytes("trap_unreachable"), 0x00, 2,
  ...strBytes("load32"), 0x00, 3,
  ...strBytes("store32"), 0x00, 4,
  ...strBytes("mem"), 0x02, 0,
]);

// Code bodies:
// func 0: local.get 0, local.get 1, i32.add, end
const body0 = [0, 0x20, 0, 0x20, 1, 0x6a, 0x0b];
// func 1: local.get 0, local.get 1, i32.div_s, end
const body1 = [0, 0x20, 0, 0x20, 1, 0x6d, 0x0b];
// func 2: unreachable, end
const body2 = [0, 0x00, 0x0b];
// func 3: local.get 0, i32.load align=2 offset=0, end
const body3 = [0, 0x20, 0, 0x28, 2, 0, 0x0b];
// func 4: local.get 0, local.get 1, i32.store align=2 offset=0, end
const body4 = [0, 0x20, 0, 0x20, 1, 0x36, 2, 0, 0x0b];

const codeSec = section(10, [
  5,
  body0.length, ...body0,
  body1.length, ...body1,
  body2.length, ...body2,
  body3.length, ...body3,
  body4.length, ...body4,
]);

const mod1 = new WebAssembly.Module(buildWasm([...typeSec, ...funcSec, ...memSec, ...exportSec, ...codeSec]));
const inst1 = new WebAssembly.Instance(mod1);
const ex = inst1.exports;

// Normal execution
assert(ex.add(19, 23) === 42, "wasm add");
assert(ex.div(84, 2) === 42, "wasm div");
ex.store32(1024, 0x0badcafe | 0);
assert(ex.load32(1024) === (0x0badcafe | 0), "wasm store32/load32");

// Trap 1: unreachable
assertThrowsRuntimeError(() => ex.trap_unreachable(), "wasm unreachable");

// Trap 2: integer divide by zero
assertThrowsRuntimeError(() => ex.div(100, 0), "wasm div0");

// Trap 3: out-of-bounds memory read & write (past 64 KiB page)
assertThrowsRuntimeError(() => ex.load32(65536), "wasm OOB load32 at 65536");
assertThrowsRuntimeError(() => ex.load32(0x100000), "wasm OOB load32 at 1MiB");
assertThrowsRuntimeError(() => ex.store32(65536, 123), "wasm OOB store32 at 65536");

// Ensure normal execution & memory.grow still work after recovering from traps!
assert(ex.add(7, 8) === 15, "wasm add after traps");
assert(ex.load32(1024) === (0x0badcafe | 0), "wasm memory intact after traps");
const prevPages = ex.mem.grow(1);
assert(prevPages === 1, "wasm memory.grow");
ex.store32(65536, 0x13572468);
assert(ex.load32(65536) === 0x13572468, "wasm grown page read/write");

// Module 2: Wasm SIMD (v128.const + i32x4.add + i32x4.extract_lane)
// type: () -> i32
const simdTypeSec = section(1, [1, 0x60, 0, 1, 0x7f]);
const simdFuncSec = section(3, [1, 0]);
const simdExportSec = section(7, [1, ...strBytes("simd_add"), 0x00, 0]);
// v128.const (1,2,3,4), v128.const (10,20,30,40), i32x4.add (0xfd 0xae 0x01), i32x4.extract_lane 2 (0xfd 0x1b 2)
const v1 = [1,0,0,0, 2,0,0,0, 3,0,0,0, 4,0,0,0];
const v2 = [10,0,0,0, 20,0,0,0, 30,0,0,0, 40,0,0,0];
const simdBody = [
  0,
  0xfd, 0x0c, ...v1,
  0xfd, 0x0c, ...v2,
  0xfd, 0xae, 0x01,
  0xfd, 0x1b, 2,
  0x0b,
];
const simdCodeSec = section(10, [1, simdBody.length, ...simdBody]);
const mod2 = new WebAssembly.Module(buildWasm([...simdTypeSec, ...simdFuncSec, ...simdExportSec, ...simdCodeSec]));
const inst2 = new WebAssembly.Instance(mod2);
assert(inst2.exports.simd_add() === 33, "wasm SIMD i32x4.add lane 2 === 33");

print("PASS wasm_and_traps");
