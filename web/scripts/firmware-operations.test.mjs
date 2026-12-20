import assert from "node:assert/strict";
import test from "node:test";
import { rankImportCalls } from "./firmware-operations.mjs";

const fnid = 0xd208f91d;
const modules = [{ imports: [
  { module: "sceNp", fnid, name: "sceNpUtilCmpNpId", policy: "guest-aot" },
  { module: "vshnet", fnid, policy: "runtime-binding" },
] }];

test("resolved HLE routes distinguish providers sharing a NID", () => {
  const calls = [
    { fnid, hle: 19, guest: 0, transfers: 0, provider: { module: "vshnet", fnid } },
    { fnid, hle: 4, guest: 0, transfers: 0, provider: { module: "sceNp", fnid } },
    { fnid, hle: 0, guest: 2, transfers: 0, guestTarget: 0x10000 },
  ];
  const all = rankImportCalls(modules, { dropped: 0, calls }, { top: 10 });
  assert.equal(all.ambiguous, 1);
  assert.equal(all.hle, 23);
  assert.deepEqual(all.calls[0].candidates, ["vshnet.0xd208f91d"]);
  assert.deepEqual(all.calls[1].candidates, ["sceNp.sceNpUtilCmpNpId"]);
  assert.equal(all.calls[1].staticLinkPolicy, "guest-aot");
  assert.equal(all.calls[1].audit.coverage, "unverified");
  assert.equal(all.calls[2].guestTarget, 0x10000);

  const vsh = rankImportCalls(modules, { dropped: 0, calls }, { top: 10, search: /vshnet/ });
  assert.equal(vsh.hle, 19);
  assert.equal(vsh.guest, 2);
});
