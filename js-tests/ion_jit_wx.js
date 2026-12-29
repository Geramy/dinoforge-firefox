// Baseline + IonMonkey JIT + strict W^X verification for SpiderMonkey on DinoForgeOS.
// Run with --ion-eager and default tiers to exercise RW <-> RX mprotect/VmoProtect flips
// and I-cache invalidation across dynamically generated JS functions.
"use strict";

function assert(cond, msg) {
  if (!cond) {
    throw new Error("ASSERTION FAILED: " + msg);
  }
}

// 1. Tight numeric loop triggering Baseline -> Ion compilation
function hotSum(n) {
  let acc = 0;
  for (let i = 0; i < n; i++) {
    acc = (acc + ((i * 31) ^ (i >>> 3))) | 0;
  }
  return acc;
}

let expected = hotSum(100);
for (let k = 0; k < 50; k++) {
  assert(hotSum(100) === expected, "hotSum deterministic across OSR/Ion");
}
const big = hotSum(100000);
assert(typeof big === "number" && (big | 0) === big, "hotSum 100k");

// 2. Floating-point + typed array arithmetic (exercises SIMD/FPU Ion lowering)
function dotProduct(a, b) {
  let s = 0.0;
  for (let i = 0; i < a.length; i++) {
    s += a[i] * b[i];
  }
  return s;
}

const vecA = new Float64Array(512);
const vecB = new Float64Array(512);
for (let i = 0; i < 512; i++) {
  vecA[i] = (i + 1) * 0.5;
  vecB[i] = 2.0;
}
for (let iter = 0; iter < 40; iter++) {
  const dp = dotProduct(vecA, vecB);
  assert(dp === 512 * 513 * 0.5, "dotProduct Ion precision: " + dp);
}

// 3. Polymorphic IC + class hierarchy (exercises CacheIR + Ion IC stubs + W^X flips)
class Vec2 {
  constructor(x, y) { this.x = x; this.y = y; }
  norm2() { return this.x * this.x + this.y * this.y; }
}
class Vec3 extends Vec2 {
  constructor(x, y, z) { super(x, y); this.z = z; }
  norm2() { return this.x * this.x + this.y * this.y + this.z * this.z; }
}

function sumNorms(arr) {
  let total = 0;
  for (let i = 0; i < arr.length; i++) {
    total += arr[i].norm2();
  }
  return total;
}

const objs = [];
for (let i = 0; i < 64; i++) {
  objs.push((i & 1) === 0 ? new Vec2(3, 4) : new Vec3(1, 2, 2));
}
for (let iter = 0; iter < 60; iter++) {
  assert(sumNorms(objs) === 32 * 25 + 32 * 9, "polymorphic norm2 sum");
}

// 4. Repeated dynamic JIT compilation (`new Function`) to stress RW <-> RX W^X + icache flush
let dynTotal = 0;
for (let i = 1; i <= 32; i++) {
  const fn = new Function("x", "return (x * " + i + " + " + (i * 7) + ") | 0;");
  let local = 0;
  for (let j = 0; j < 200; j++) {
    local = (local + fn(j)) | 0;
  }
  dynTotal = (dynTotal + local) | 0;
}
assert(dynTotal !== 0, "dynamic JIT functions executed cleanly");

print("PASS ion_jit_wx");
