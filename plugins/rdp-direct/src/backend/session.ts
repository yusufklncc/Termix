import net from "node:net";
import type {
  PluginContext,
  PluginSshHost,
} from "@termix-ssh/plugin-sdk/backend";
import { resolveRdpBridgeOptions } from "./bridge-config.js";
import { resolveDisplaySize } from "./display-size.js";
import { FILE_FRAMES, FrameTap } from "./frame-tap.js";
import {
  acceptedFingerprint,
  certificateStore,
  parseCertificateReport,
} from "./host-certificate.js";
import { readHostSettings } from "./host-settings.js";
import {
  startRecording,
  type RdpRecorder,
  type RecordingsWriter,
} from "./recording.js";
import { openBridgeTunnel, type BridgeTunnel } from "./tunnel.js";

/** Wire frame: 4-byte ASCII magic, u32 little-endian length, payload. */
export function encodeFrame(magic: string, payload: Buffer): Buffer {
  const header = Buffer.alloc(8);
  header.write(magic, 0, 4, "ascii");
  header.writeUInt32LE(payload.length, 4);
  return Buffer.concat([header, payload]);
}

interface Socketish {
  readyState: number;
  send(data: Buffer): void;
  close(code?: number, reason?: string): void;
  on(event: string, handler: (...args: unknown[]) => void): void;
}

const OPEN = 1;

/**
 * One viewer, one bridge session.
 *
 * Core has already said who is connecting and that they may reach this host.
 * What is left is to open a TCP session to the bridge and relay its frames
 * verbatim: nothing here parses or transcodes one, because the format the
 * bridge emits is the one the browser's decoder consumes. That is the whole
 * point -- the server stays off the video path.
 */
export async function runSession({
  ctx,
  ws,
  userId,
  url,
}: {
  ctx: PluginContext;
  ws: Socketish;
  userId: string;
  url: URL;
}): Promise<void> {
  let bridge: net.Socket | null = null;
  let tunnel: BridgeTunnel | null = null;
  let recorder: RdpRecorder | null = null;

  const fail = (code: number, message: string, lost = false) => {
    try {
      // Worth another try: the browser keeps at it for a while on its own.
      if (lost) ws.send(encodeFrame("LOST", Buffer.alloc(0)));
      ws.send(encodeFrame("ERRR", Buffer.from(message, "utf8")));
    } catch {
      // socket already gone
    }
    ws.close(code, message.slice(0, 120));
  };

  const hostId = Number.parseInt(url.searchParams.get("hostId") ?? "", 10);
  if (!Number.isInteger(hostId)) {
    fail(1008, "hostId is required");
    return;
  }

  // One call: the host exists, this user may connect to it, and these are the
  // credentials for the protocol. Null covers all three, and core audits it.
  const target = await ctx.credentials.resolveHostProtocol(
    hostId,
    "rdp-direct" as never,
  );
  if (!target) {
    fail(1008, "Host not found");
    return;
  }

  const settings = await readHostSettings(ctx, hostId);
  if (!settings.enabled) {
    fail(1008, "Direct RDP is not enabled for this host");
    return;
  }

  const { width, height } = resolveDisplaySize({
    requestedWidth: url.searchParams.get("width"),
    requestedHeight: url.searchParams.get("height"),
  });

  /*
   * The certificate this host is known by. Empty on the first visit, and the
   * bridge then takes what it is shown and says which it was. A viewer who was
   * told about a changed one and agreed sends its fingerprint: that one is
   * expected, and no other.
   */
  const certificates = certificateStore(ctx, {
    userId,
    hostId,
    address: target.host.ip,
    port: settings.port,
  });
  const agreed = acceptedFingerprint(url.searchParams.get("trustCertificate"));
  const known = await certificates.expected();

  const connectRequest = {
    host: target.host.ip,
    port: settings.port,
    username: target.auth.username,
    password: target.auth.password,
    domain: target.auth.fields.domain ?? "",
    width,
    height,
    certFingerprint: agreed || known,
    // For a bridge that does not check certificates yet.
    ignoreCert: true,
    printer: settings.printing,
    copyRects: url.searchParams.get("copyRects") === "1",
    imageClipboard: url.searchParams.get("images") === "1",
    fileClipboard: settings.files && url.searchParams.get("files") === "1",
  };

  const bridgeUrl = (await ctx.settings.get<string>("bridgeUrl")) ?? "";
  const { host: bridgeHost, port: bridgePort } = resolveRdpBridgeOptions(
    bridgeUrl || undefined,
  );

  const host = {
    ...target.host,
    username: target.auth.username,
    userId: target.host.ownerUserId,
  } as unknown as PluginSshHost;

  /*
   * The bridge dials the listener, not the host, so a host core cannot reach
   * reaches it as a closed connection -- and what FreeRDP reports for that is
   * "transport layer failed". Said once, before the bridge gets that far, so
   * the screen carries the reason instead of the symptom.
   */
  let unreachableReported = false;
  const unreachable = (reason: string) => {
    if (unreachableReported) return;
    unreachableReported = true;
    fail(
      1011,
      `Failed to reach the host the way it is configured to be reached: ${reason}`,
      true,
    );
    bridge?.destroy();
    tunnel?.close();
  };

  try {
    tunnel = await openBridgeTunnel({
      ctx,
      host,
      target: { host: connectRequest.host, port: connectRequest.port },
      bridgeHost,
      onUnreachable: unreachable,
    });
    connectRequest.host = tunnel.host;
    connectRequest.port = tunnel.port;
  } catch (error) {
    fail(
      1011,
      `Failed to reach the host the way it is configured to be reached: ${
        error instanceof Error ? error.message : String(error)
      }`,
    );
    return;
  }

  /*
   * Recording is the same bytes written down, not a second description of
   * the session assembled here: what the bridge sends is already complete
   * and ordered, and playback hands it to the same decoder.
   *
   * Optional, in both senses -- without the session-recording plugin there
   * is no writer, and a host can have it switched off.
   */
  // A Promise since plugin API 2: the writer lives in another plugin's
  // process, so every call on it crosses one.
  const writer =
    await ctx.services.get<Partial<RecordingsWriter>>("recordings.writer");
  // And from another process every method looks like it is there: with the
  // plugin switched off the call itself is what fails, and a session that
  // cannot be recorded is still a session.
  const record =
    typeof writer?.enabledFor === "function" &&
    typeof writer.createFinished === "function" &&
    (await Promise.resolve(writer.enabledFor(hostId)).catch((error) => {
      ctx.log.info(
        `Not recording this session: ${error instanceof Error ? error.message : String(error)}`,
      );
      return false;
    }));
  if (record) {
    recorder = await startRecording({
      ctx,
      recordings: writer as RecordingsWriter,
      hostId,
      userId,
    });
  }

  bridge = net.createConnection({ host: bridgeHost, port: bridgePort });
  bridge.setNoDelay(true);

  bridge.on("connect", () => {
    bridge?.write(
      encodeFrame("CONN", Buffer.from(JSON.stringify(connectRequest), "utf8")),
    );
  });

  // A session that ends says so. A bridge that is restarted does not: its
  // connection just closes, and that is a break rather than an end.
  let saidGoodbye = false;
  const goodbye = () => {
    saidGoodbye = true;
  };

  const tap = new FrameTap(
    {
      ERRR: goodbye,
      "BYE ": goodbye,
      CERT: (payload) => {
        const report = parseCertificateReport(payload);
        if (!report?.accepted || report.fingerprint === known) return;
        ctx.log.info(
          `Direct RDP host ${hostId} certificate ${known ? "replaced by the viewer" : "remembered"}: ${report.fingerprint}`,
        );
        certificates
          .remember(report.fingerprint, report.subject)
          .catch((error: unknown) => {
            ctx.log.warn(
              `Could not remember the certificate of host ${hostId}: ${error instanceof Error ? error.message : String(error)}`,
            );
          });
      },
    },
    /*
     * A recording shows what was on the screen. Files that went over the
     * clipboard were not, and whoever may watch it was not given them.
     */
    { without: FILE_FRAMES, write: (bytes) => recorder?.write(bytes) },
  );

  bridge.on("data", (chunk: Buffer) => {
    tap.push(chunk);
    if (ws.readyState === OPEN) ws.send(chunk);
  });

  bridge.on("error", (error: Error) => {
    ctx.log.error(`RDP bridge socket error: ${error.message}`);
    fail(1011, "Failed to reach the RDP bridge", true);
  });

  let untrack: (() => void) | null = null;

  const teardown = () => {
    // Released once: held, the host read online for good, since a tracked
    // session is taken as proof without asking the host.
    untrack?.();
    untrack = null;
    bridge?.destroy();
    bridge = null;
    tunnel?.close();
    tunnel = null;
    void recorder?.close();
    recorder = null;
  };

  bridge.on("close", () => {
    teardown();
    if (ws.readyState !== OPEN) return;
    if (saidGoodbye) ws.close(1000, "Session ended");
    else fail(1011, "The connection to the RDP bridge was lost", true);
  });

  ws.on("message", (raw: unknown) => {
    if (!bridge || bridge.destroyed) return;
    // Input frames are framed by the browser already; pass them through.
    const buffer = Array.isArray(raw)
      ? Buffer.concat(raw as Buffer[])
      : Buffer.isBuffer(raw)
        ? raw
        : Buffer.from(raw as ArrayBuffer);
    bridge.write(buffer);
  });

  ws.on("close", teardown);
  ws.on("error", teardown);

  untrack = ctx.hosts.trackSession(hostId);
  ctx.log.info(`Direct RDP session started for host ${hostId} (${userId})`);
}
