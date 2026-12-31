import { describe, expect, it } from "vitest";
import type { PluginContext } from "@termix-ssh/plugin-sdk/backend";
import {
  acceptedFingerprint,
  certificateStore,
  parseCertificateReport,
} from "../../src/backend/host-certificate";

const A = "a".repeat(64);

function context() {
  const rows = new Map<string, unknown>();
  return {
    kv: {
      get: async (key: string) => rows.get(key) ?? null,
      set: async (key: string, value: unknown) => void rows.set(key, value),
    },
  } as unknown as PluginContext;
}

const where = { userId: "u1", hostId: 7, address: "10.0.0.1", port: 3389 };

describe("the certificate a host is known by", () => {
  it("is nothing on the first visit and the same one after", async () => {
    const ctx = context();
    expect(await certificateStore(ctx, where).expected()).toBe("");
    await certificateStore(ctx, where).remember(A, "CN=win");
    expect(await certificateStore(ctx, where).expected()).toBe(A);
  });

  it.each([
    ["another viewer", { userId: "u2" }],
    ["another host", { hostId: 8 }],
    ["another address", { address: "10.0.0.2" }],
    ["another port", { port: 3390 }],
  ])("does not carry over to %s", async (_, change) => {
    const ctx = context();
    await certificateStore(ctx, where).remember(A, "CN=win");
    expect(
      await certificateStore(ctx, { ...where, ...change }).expected(),
    ).toBe("");
  });

  it("takes only a whole fingerprint as the viewer's agreement", () => {
    expect(acceptedFingerprint(A.toUpperCase())).toBe(A);
    for (const bad of [null, "", "yes", A.slice(1), `${A}a`])
      expect(acceptedFingerprint(bad)).toBe("");
  });

  it("does not take a broken report for an accepted certificate", () => {
    const report = (value: unknown) =>
      parseCertificateReport(Buffer.from(JSON.stringify(value)));
    expect(report({ fingerprint: A, accepted: true, subject: "s" })).toEqual({
      fingerprint: A,
      accepted: true,
      subject: "s",
    });
    expect(report({ fingerprint: A, accepted: "true" })?.accepted).toBe(false);
    expect(report({ fingerprint: "x", accepted: true })).toBeNull();
    expect(parseCertificateReport(Buffer.from("{"))).toBeNull();
  });
});
