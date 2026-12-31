import type { PluginContext } from "@termix-ssh/plugin-sdk/backend";

const SHA256_HEX = /^[0-9a-f]{64}$/;

/**
 * Remembers the certificate a host showed, per viewer.
 *
 * Windows signs its own certificate, so nothing says who a host is except that
 * it is the same one as last time. Per viewer rather than per host: someone a
 * host is shared with must not be able to accept a new certificate for its
 * owner. The address is part of the key, because a host pointed at another
 * machine is a different question, not a changed answer.
 */
export function certificateStore(
  ctx: PluginContext,
  where: { userId: string; hostId: number; address: string; port: number },
) {
  const key = `cert:${where.userId}:${where.hostId}:${where.address.toLowerCase()}:${where.port}`;
  return {
    async expected(): Promise<string> {
      const stored = await ctx.kv.get(key);
      const fingerprint = (stored as { fingerprint?: unknown } | null)
        ?.fingerprint;
      return typeof fingerprint === "string" && SHA256_HEX.test(fingerprint)
        ? fingerprint
        : "";
    },
    async remember(fingerprint: string, subject: string): Promise<void> {
      await ctx.kv.set(key, {
        fingerprint,
        subject: subject.slice(0, 300),
        seenAt: new Date().toISOString(),
      });
    },
  };
}

/** A fingerprint the viewer agreed to, or nothing if it is not one. */
export function acceptedFingerprint(value: string | null): string {
  const normalized = (value ?? "").toLowerCase();
  return SHA256_HEX.test(normalized) ? normalized : "";
}

/** What the bridge reports about the certificate it was shown. */
export function parseCertificateReport(
  payload: Buffer,
): { fingerprint: string; accepted: boolean; subject: string } | null {
  try {
    const report = JSON.parse(payload.toString("utf8")) as Record<
      string,
      unknown
    >;
    const fingerprint = String(report.fingerprint ?? "").toLowerCase();
    if (!SHA256_HEX.test(fingerprint)) return null;
    return {
      fingerprint,
      accepted: report.accepted === true,
      subject: String(report.subject ?? ""),
    };
  } catch {
    return null;
  }
}
