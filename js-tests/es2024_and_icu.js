// ES2024 + ICU Unicode verification suite for SpiderMonkey on DinoForgeOS.
"use strict";

function assert(cond, msg) {
  if (!cond) {
    throw new Error("ASSERTION FAILED: " + msg);
  }
}

// 1. Object.groupBy & Map.groupBy (ES2024)
const items = [
  { name: "alpha", kind: "a", n: 1 },
  { name: "beta", kind: "b", n: 2 },
  { name: "gamma", kind: "a", n: 3 },
];
const groupedObj = Object.groupBy(items, (x) => x.kind);
assert(groupedObj.a.length === 2 && groupedObj.b.length === 1, "Object.groupBy");
const groupedMap = Map.groupBy(items, (x) => x.n % 2);
assert(groupedMap.get(1).length === 2 && groupedMap.get(0).length === 1, "Map.groupBy");

// 2. Promise.withResolvers (ES2024)
const { promise, resolve } = Promise.withResolvers();
assert(typeof resolve === "function" && promise instanceof Promise, "Promise.withResolvers");

// 3. String.prototype.isWellFormed / toWellFormed (ES2024)
assert("hello\u{1F995}".isWellFormed() === true, "well-formed emoji");
assert("ab\uD800cd".isWellFormed() === false, "lone surrogate");
assert("ab\uD800cd".toWellFormed() === "ab\uFFFDcd", "toWellFormed replacement");

// 4. RegExp v-flag Unicode set notation (ES2024)
const reGreek = /^[\p{Script=Greek}&&\p{Letter}]+$/v;
assert(reGreek.test("ΑλφαΩμέγα") === true, "RegExp v-flag Greek letters");
assert(reGreek.test("Alpha") === false, "RegExp v-flag rejects Latin");

// 5. Resizable ArrayBuffer & transfer (ES2024)
const rab = new ArrayBuffer(16, { maxByteLength: 64 });
new Uint32Array(rab)[0] = 0x12345678;
rab.resize(32);
assert(rab.byteLength === 32 && new Uint32Array(rab)[0] === 0x12345678, "Resizable ArrayBuffer");
const transferred = rab.transfer(40);
assert(rab.detached === true && transferred.byteLength === 40, "ArrayBuffer.transfer");
assert(new Uint32Array(transferred)[0] === 0x12345678, "Transferred data preserved");

// 6. ICU Intl APIs (Collator, NumberFormat, DateTimeFormat, PluralRules)
assert(typeof Intl !== "undefined", "Intl enabled");
const nf = new Intl.NumberFormat("en-US", { style: "currency", currency: "USD" });
assert(nf.format(1234.5) === "$1,234.50", "Intl.NumberFormat: " + nf.format(1234.5));

const deCollator = new Intl.Collator("de-DE-u-co-phonebk");
assert(deCollator.compare("ä", "z") < 0, "Intl.Collator de-DE phonebook");

const pr = new Intl.PluralRules("en-US");
assert(pr.select(1) === "one" && pr.select(2) === "other", "Intl.PluralRules");

const dtf = new Intl.DateTimeFormat("en-US", { timeZone: "UTC", year: "numeric", month: "2-digit", day: "2-digit" });
const formattedDate = dtf.format(new Date(Date.UTC(2026, 11, 28)));
assert(formattedDate === "12/28/2026", "Intl.DateTimeFormat: " + formattedDate);

print("PASS es2024_and_icu");
