// Direct unit tests for the JavaScript runtime's own helpers
// (comp/runtime/js/runtime.js).
//
//   node --test web/tests/runtime.test.cjs
//
// The op surface is exercised end to end by comp/tests/conformance.sh (every
// case runs on an emitted program under node). These tests go after the
// internals a program cannot isolate: i64 wrapping, the numeric-context
// table, equality, truthiness, error protocol, and the fixes the two
// runtimes share. Each mirrors a check in comp/runtime/c/selftest.c, so the
// C and JS runtimes are held to the same contract from both sides.
"use strict";
const { test } = require("node:test");
const assert = require("node:assert/strict");
const fs = require("node:fs");
const path = require("node:path");
const vm = require("node:vm");

const source = fs.readFileSync(
  path.join(__dirname, "..", "..", "comp", "runtime", "js", "runtime.js"),
  "utf8"
);
// the runtime file is an IIFE assigning a top-level `var RT`
const RT = vm.runInNewContext(source + "\nRT;", {});

/** Run one op over a fresh data stack and return the single result cell. */
async function run(op, ...cells) {
  const rt = RT.makeRt();
  for (const c of cells) rt.st.push(c);
  await RT[op](rt);
  return RT.pop(rt, "");
}

const num = (c) => RT.toNumber(c);
/** The runtime lives in its own vm realm: copy a list cell's payload here
 *  before deep-comparing (cross-realm arrays fail strict prototype checks). */
const list = (c) => Array.from(c.v, (x) => x.v);

test("cells and i64 wrap", async () => {
  assert.equal(RT.I(42n).v, 42n);
  assert.equal(RT.F(2.5).v, 2.5);
  const r = await run("op_add", RT.I((1n << 63n) - 1n), RT.I(1n));
  assert.equal(r.t, "i");
  assert.equal(r.v, -(1n << 63n), "int addition wraps at 64 bits");
});

test("numeric context (SPEC Numeric context)", async () => {
  assert.equal(num(RT.S("0x1A")), 26);
  assert.equal(num(RT.S("  \t")), 0, "whitespace-only string is 0");
  assert.ok(Number.isNaN(num(RT.S("hello"))), "non-numeric string is NaN");
  assert.equal(num(RT.N()), 0, "null is 0");
  assert.equal(num(RT.B(true)), 1);
  assert.equal(num(RT.B(false)), 0);
  assert.ok(Number.isNaN(num(RT.A(() => {}))), "a fn cell is never a number");
  const r = await run("op_add", RT.S("5"), RT.I(3n));
  assert.equal(num(r), 8, "a string coerces by content");
});

test("equality (SPEC Equality)", async () => {
  assert.equal((await run("op_eq", RT.S("ab"), RT.S("ab"))).v, 1n, "strings compare by content");
  assert.equal((await run("op_eq", RT.S("ab"), RT.S("ac"))).v, 0n);
  assert.equal((await run("op_eq", RT.S("3"), RT.I(3n))).v, 1n, "eq is loose");
  assert.equal((await run("op_eq", RT.N(), RT.I(0n))).v, 1n, "null eq 0");
  assert.equal((await run("op_seq", RT.I(1n), RT.F(1))).v, 0n, "structural_equal is strict");
  assert.equal((await run("op_seq", RT.B(true), RT.I(1n))).v, 0n);
  assert.equal((await run("op_seq", RT.S("ab"), RT.S("ab"))).v, 1n);
});

test("truthiness (SPEC Truthiness)", () => {
  assert.equal(RT.truthy(RT.I(0n)), false);
  assert.equal(RT.truthy(RT.I(1n)), true);
  assert.equal(RT.truthy(RT.S("")), false);
  assert.equal(RT.truthy(RT.S("a")), true);
  assert.equal(RT.truthy(RT.N()), false);
});

test("errors carry the die message", async () => {
  const rt = RT.makeRt();
  assert.throws(() => RT.die(rt, "boom"), (e) => e.nkErr === 1 && e.nkMsg === "boom");
  await assert.rejects(run("op_topn", RT.L([RT.I(1n)]), RT.I(2n)), /TOPN: not a dict/);
  await assert.rejects(run("op_lpop", RT.I(7n)), /POP: not a list/);
});

test("split yields the pieces and never touches its source", async () => {
  const r = await run("op_split", RT.S("a,b,c"), RT.S(","));
  assert.equal(r.t, "l");
  assert.deepEqual(list(r), ["a", "b", "c"]);
});

test("regex_match returns the matches and their count", async () => {
  const r = await run("op_match", RT.S("foo@bar.io"), RT.S("[a-z]+@[a-z]+\\.io"));
  const [matches, count] = r.v;
  assert.deepEqual(list(matches), ["foo@bar.io"]);
  assert.equal(count.v, 1n);
});
