import { describe, expect, it } from "vitest";

import { requestJoin, resolveFailed, resolveJoined } from "./pendingJoins";

describe("resolveJoined", () => {
  it("recognizes a join this tab requested, once", () => {
    const first = resolveJoined(requestJoin([], "g_1"), "g_1");
    expect(first).toEqual({ pending: [], requestedHere: true });
    expect(resolveJoined(first.pending, "g_1").requestedHere).toBe(false);
  });

  it("does not claim a join from another tab, and keeps this tab's own request", () => {
    expect(resolveJoined([], "g_1")).toEqual({ pending: [], requestedHere: false });
    expect(resolveJoined(["g_1"], "g_2")).toEqual({ pending: ["g_1"], requestedHere: false });
  });

  it("removes one request at a time when Join was clicked twice", () => {
    const pending = requestJoin(requestJoin([], "g_1"), "g_1");
    expect(resolveJoined(pending, "g_1")).toEqual({ pending: ["g_1"], requestedHere: true });
  });
});

describe("resolveFailed", () => {
  it("drops the oldest request, so a later join of that guild elsewhere is not claimed", () => {
    const pending = resolveFailed(["g_1", "g_2"]);
    expect(resolveJoined(pending, "g_1").requestedHere).toBe(false);
    expect(resolveJoined(pending, "g_2").requestedHere).toBe(true);
  });

  it("is a no-op with nothing pending", () => {
    expect(resolveFailed([])).toEqual([]);
  });
});
