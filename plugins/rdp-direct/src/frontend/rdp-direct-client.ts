import { attachKeyboardLock, type KeyboardLockState } from "./keyboard-lock.ts";
// Built separately and imported as a URL: esbuild does not understand Vite's
// new Worker(new URL(...)), and the decoder has to be off the main thread.
import decoderWorkerUrl from "./generated/rdp-decoder.worker.js?url";
import { encodeRdpFrame, readHelo, RdpFrameReader } from "./rdp-wire.ts";
import { createRdpRenderer } from "./rdp-render.ts";
import type { PrintedDocument } from "./rdp-print.ts";
import {
  PTR_FLAGS_DOWN,
  PTR_FLAGS_MOVE,
  PTR_XFLAGS_DOWN,
  rdpButtonFlag,
  rdpExtendedButtonFlag,
  rdpKeyEvent,
  rdpWheelEvent,
} from "./rdp-scancode.ts";

/**
 * Browser half of the direct RDP path.
 *
 * Frames arrive already framed by the bridge and are handed to the decoder
 * worker without being copied through the main thread's rendering path. Input
 * goes back as the same wire format.
 */

export type RdpDirectState = "connecting" | "connected" | "closed" | "failed";

/** Frames painted in the last sampling window, measured in the worker. */
export interface RdpDirectStats {
  /** Frames painted since the session began. */
  decoded: number;
  /** Frames painted during this window. */
  painted: number;
  elapsedMs: number;
  fps: number;
  /** Why frames did not reach the canvas; all zero on a healthy session. */
  drops: {
    unconfigured: number;
    unparsed: number;
    noKey: number;
    decodeError: number;
  };
  decoderState: string;
}

export interface RdpDirectOptions {
  hostId: number;
  /** The canvas is created inside this element; see connectRdpDirect. */
  surface: HTMLElement;
  /**
   * Where to connect, as core minted it: the URL and the subprotocols that
   * carry the session. Built by the caller, which holds the plugin app, so
   * this file never has to work out an address or pass a token in a query.
   */
  wsTarget: { url: string; protocols?: string[] };
  /**
   * `lost` marks an end that trying again may undo: a connection that broke or
   * a host out of reach for now, as opposed to one that said no.
   */
  onState(state: RdpDirectState, detail?: string, lost?: boolean): void;
  /** The host showed another certificate than before and was not connected to. */
  onCertificateChanged?(change: CertificateChange): void;
  /** A changed certificate the viewer has agreed to, as its fingerprint. */
  trustCertificate?: string;
  onResize?(width: number, height: number): void;
  /**
   * Painted frame rate, sampled roughly every five seconds. The bridge reports
   * what the server produced; this reports what actually reached the canvas,
   * and the gap between them is the decoder falling behind.
   */
  onStats?(stats: RdpDirectStats): void;
  /**
   * Whether reserved browser shortcuts reach the remote desktop. Only some
   * browsers grant the lock, and a viewer whose Ctrl+W closes the tab deserves
   * to know why.
   */
  onKeyboardLock?(state: KeyboardLockState, detail?: string): void;
  /**
   * A condition worth telling the viewer that the session nonetheless
   * survives. `no-h264` means the host draws without H.264, so the slow
   * fallback is carrying the picture.
   */
  onNotice?(code: string): void;
  /** A document the remote desktop printed, ready to save. */
  onPrinted?(document: PrintedDocument): void;
}

export interface CertificateChange {
  fingerprint: string;
  expected: string;
  subject: string;
  issuer: string;
}

/* How long the window has to keep still before the desktop follows it. A
 * splitter being dragged would otherwise ask for a new desktop at every step. */
const RESIZE_SETTLE_MS = 350;
const MIN_DESKTOP_EDGE = 200;

export interface RdpDirectHandle {
  close(): void;
}

/*
 * Firefox exposes navigator.clipboard.readText but will not let a page call it
 * without an extension, so reading the local clipboard has to be skipped there
 * rather than attempted and caught.
 *
 * Defined here rather than imported from the Guacamole feature: this path
 * borrowed that helper once, and upstream removing it in 2.8.0 broke the build.
 * A renderer that does not depend on the other renderer's internals cannot
 * break that way again.
 */
function isFirefoxBrowser(userAgent = navigator.userAgent): boolean {
  return /(?:Firefox|FxiOS)\//.test(userAgent);
}

/** Only a refusal is news: an accepted certificate is remembered, not shown. */
function readCertificateChange(payload: Uint8Array): CertificateChange | null {
  try {
    const report = JSON.parse(new TextDecoder().decode(payload)) as Record<
      string,
      unknown
    >;
    if (report.accepted !== false || !report.expected) return null;
    return {
      fingerprint: String(report.fingerprint ?? ""),
      expected: String(report.expected),
      subject: String(report.subject ?? ""),
      issuer: String(report.issuer ?? ""),
    };
  } catch {
    return null;
  }
}

export function connectRdpDirect({
  hostId,
  surface,
  wsTarget,
  onState: onStateChange,
  onCertificateChanged,
  trustCertificate,
  onResize,
  onStats,
  onKeyboardLock,
  onNotice,
  onPrinted,
}: RdpDirectOptions): RdpDirectHandle {
  // Whatever ends the session first is the reason; what follows from it (the
  // bridge saying goodbye, the socket closing) must not replace it.
  let ended = false;
  let lost = false;
  const onState = (state: RdpDirectState, detail?: string) => {
    if (closed || ended) return;
    if (state === "failed" || state === "closed") ended = true;
    onStateChange(state, detail, lost);
  };
  let closed = false;

  const url = new URL(wsTarget.url);
  if (trustCertificate)
    url.searchParams.set("trustCertificate", trustCertificate);
  url.searchParams.set("hostId", String(hostId));

  const rect = surface.getBoundingClientRect();
  url.searchParams.set("width", String(Math.round(rect.width) || 1920));
  url.searchParams.set("height", String(Math.round(rect.height) || 1080));

  // A bridge only sends CPYR to a browser that says it can: one that skipped it
  // would show the wrong picture from then on.
  url.searchParams.set("copyRects", "1");

  const worker = new Worker(decoderWorkerUrl, { type: "module" });

  // The canvas is created here rather than taken from React. A canvas can only
  // ever be transferred to a worker once, and React reuses the same element
  // across effect runs -- under StrictMode's double invoke that second transfer
  // throws, and an exception escaping the effect unmounts the whole app.
  const canvas = document.createElement("canvas");
  canvas.className =
    "absolute inset-0 w-full h-full object-contain pointer-events-none";
  surface.appendChild(canvas);

  const offscreen = canvas.transferControlToOffscreen();
  worker.postMessage({ type: "init", canvas: offscreen }, [offscreen]);

  const renderer = createRdpRenderer({ worker, surface, onResize, onPrinted });

  // A browser will not start audio until the page has been interacted with.
  // The click that focuses the session is that interaction, so the first one
  // is what lets the sound through.
  const resumeAudio = () => renderer.resumeAudio();
  surface.addEventListener("pointerdown", resumeAudio);
  surface.addEventListener("keydown", resumeAudio);

  // An exception thrown inside the worker never reaches onmessage. Without
  // this it is logged to the console and the session stays connected,
  // painting nothing -- the one failure a viewer has no way to diagnose.
  worker.addEventListener("error", (event) => {
    onState("failed", event.message || "decoder worker failed");
  });

  worker.onmessage = (event: MessageEvent) => {
    if (event.data?.type === "error") onState("failed", event.data.message);
    else if (event.data?.type === "painted") {
      // Sent once the frame is on the canvas, not when it arrived: the bridge
      // reads the answers as how far this browser has got, and holds back
      // while it is behind.
      const payload = new Uint8Array(4);
      new DataView(payload.buffer).setUint32(0, event.data.frameId, true);
      send("FACK", payload);
    } else if (event.data?.type === "decoder-unusable") {
      // Ask the bridge to decode instead. It already does this for codecs the
      // passthrough never carried, and the result is a picture rather than a
      // black screen.
      send("NOAV", new Uint8Array(0));
      onNotice?.("server-decode");
    } else if (event.data?.type === "stats" && onStats) {
      const { decoded, painted, elapsedMs, drops, decoderState } = event.data;
      onStats({
        decoded,
        painted,
        elapsedMs,
        fps: elapsedMs > 0 ? (painted * 1000) / elapsedMs : 0,
        drops,
        decoderState,
      });
    }
  };

  const socket = new WebSocket(url.toString(), wsTarget.protocols);
  socket.binaryType = "arraybuffer";

  const reader = new RdpFrameReader();
  let remote = { width: 0, height: 0 };

  const send = (magic: string, payload: Uint8Array) => {
    if (socket.readyState === WebSocket.OPEN) {
      socket.send(encodeRdpFrame(magic, payload));
    }
  };

  const u16 = (...values: number[]) => {
    const out = new Uint8Array(values.length * 2);
    const view = new DataView(out.buffer);
    values.forEach((value, index) => view.setUint16(index * 2, value, true));
    return out;
  };

  /* ---- clipboard ---- */

  /*
   * Text both ways.
   *
   * Incoming is simple: the bridge sends what was copied on the remote side and
   * it goes to the local clipboard.
   *
   * Outgoing cannot be: a page may only read the clipboard while focused and
   * with permission, so there is no event that says "the user copied
   * something". The guacd path solves this by reading on focus, and this
   * follows it -- including skipping Firefox, where the read is gated in a way
   * that makes it fail rather than prompt.
   */
  const sendClipboardToRemote = () => {
    if (isFirefoxBrowser() || !navigator.clipboard?.readText) return;
    navigator.clipboard
      .readText()
      .then((text) => {
        if (text) send("CLIP", new TextEncoder().encode(text));
      })
      // Denied permission or an unfocused document. Neither is worth
      // reporting: the session works, this one direction does not.
      .catch(() => {});
  };

  const receiveClipboard = (payload: Uint8Array) => {
    const text = new TextDecoder().decode(payload);
    if (!text || !navigator.clipboard?.writeText) return;
    navigator.clipboard.writeText(text).catch(() => {});
  };

  /* ---- cursor ---- */

  /*
   * The remote cursor arrives as its own update rather than baked into the
   * video, so it has to be drawn here or the desktop loses every shape it uses
   * to say what a spot does -- resize handles, the text I-beam, the spinner.
   *
   * It becomes a CSS cursor on the surface rather than a sprite on the canvas:
   * the browser then moves it at the mouse's rate instead of the stream's, so
   * it stays responsive at any frame rate, and it cannot lag behind the pointer
   * the way a painted one would.
   */

  /* ---- input ---- */

  const toRemote = (clientX: number, clientY: number) => {
    if (!remote.width || !remote.height) return null;
    const box = canvas.getBoundingClientRect();
    if (box.width <= 0 || box.height <= 0) return null;

    const scale = Math.min(
      box.width / remote.width,
      box.height / remote.height,
    );
    const offsetX = (box.width - remote.width * scale) / 2;
    const offsetY = (box.height - remote.height * scale) / 2;
    const x = (clientX - box.left - offsetX) / scale;
    const y = (clientY - box.top - offsetY) / scale;
    if (x < 0 || y < 0 || x > remote.width || y > remote.height) return null;
    return { x: Math.round(x), y: Math.round(y) };
  };

  let last = { x: 0, y: 0 };
  const heldKeys = new Set<string>();

  const onPointerMove = (event: PointerEvent) => {
    const point = toRemote(event.clientX, event.clientY);
    if (!point) return;
    last = point;
    send("MOUS", u16(PTR_FLAGS_MOVE, point.x, point.y));
  };

  const onPointerDown = (event: PointerEvent) => {
    surface.focus();
    // Clicking into the session is the moment before a paste, and the moment
    // the document is certainly focused enough to read the clipboard.
    sendClipboardToRemote();
    const point = toRemote(event.clientX, event.clientY) ?? last;
    last = point;

    const flag = rdpButtonFlag(event.button);
    if (flag !== null) {
      send("MOUS", u16(flag | PTR_FLAGS_DOWN, point.x, point.y));
      return;
    }
    const extended = rdpExtendedButtonFlag(event.button);
    if (extended !== null) {
      send("EMOU", u16(extended | PTR_XFLAGS_DOWN, point.x, point.y));
    }
  };

  const onPointerUp = (event: PointerEvent) => {
    const point = toRemote(event.clientX, event.clientY) ?? last;
    last = point;

    const flag = rdpButtonFlag(event.button);
    if (flag !== null) {
      send("MOUS", u16(flag, point.x, point.y));
      return;
    }
    const extended = rdpExtendedButtonFlag(event.button);
    if (extended !== null) {
      send("EMOU", u16(extended, point.x, point.y));
    }
  };

  const onWheel = (event: WheelEvent) => {
    event.preventDefault();
    const wheel = rdpWheelEvent(event.deltaX, event.deltaY);
    if (!wheel) return;
    send("MOUS", u16(wheel.flags, last.x, last.y));
  };

  const onContextMenu = (event: Event) => event.preventDefault();

  const onKeyDown = (event: KeyboardEvent) => {
    const key = rdpKeyEvent(event.code, true);
    if (!key) return;
    event.preventDefault();
    heldKeys.add(event.code);
    send("KEYE", u16(key.flags, key.code));
  };

  const onKeyUp = (event: KeyboardEvent) => {
    const key = rdpKeyEvent(event.code, false);
    if (!key) return;
    event.preventDefault();
    heldKeys.delete(event.code);
    send("KEYE", u16(key.flags, key.code));
  };

  /** A modifier held while focus leaves would otherwise stay down remotely. */
  const releaseAll = () => {
    for (const code of heldKeys) {
      const key = rdpKeyEvent(code, false);
      if (key) send("KEYE", u16(key.flags, key.code));
    }
    heldKeys.clear();
  };

  // Reserved browser shortcuts -- Ctrl+W above all -- cannot be stopped with
  // preventDefault, so Ctrl+W in a remote session closes the Termix tab. The
  // lock claims them, but only while fullscreen, which the app already has a
  // control for.
  const keyboardLock = attachKeyboardLock({ onState: onKeyboardLock });

  surface.addEventListener("pointermove", onPointerMove);
  surface.addEventListener("pointerdown", onPointerDown);
  surface.addEventListener("pointerup", onPointerUp);
  surface.addEventListener("wheel", onWheel, { passive: false });
  surface.addEventListener("contextmenu", onContextMenu);
  surface.addEventListener("keydown", onKeyDown);
  surface.addEventListener("keyup", onKeyUp);
  surface.addEventListener("blur", releaseAll);
  window.addEventListener("blur", releaseAll);

  /* ---- size ---- */

  // The desktop follows the window. Scaling a picture of the old size is what
  // made text blurred after the tab was split or the browser resized.
  let asked = {
    width: Math.round(rect.width),
    height: Math.round(rect.height),
  };
  let settle: ReturnType<typeof setTimeout> | null = null;
  const followSize = () => {
    settle = null;
    const box = surface.getBoundingClientRect();
    const width = Math.round(box.width);
    const height = Math.round(box.height);
    // A tab that is not shown has no size, and keeps the desktop it had.
    if (width < MIN_DESKTOP_EDGE || height < MIN_DESKTOP_EDGE) return;
    if (width === asked.width && height === asked.height) return;
    // Asked again once there is a session to ask.
    if (!remote.width) return;
    asked = { width, height };
    send("SIZE", u16(width, height));
  };
  const scheduleFollow = () => {
    if (settle !== null) clearTimeout(settle);
    settle = setTimeout(followSize, RESIZE_SETTLE_MS);
  };
  const sizeObserver =
    typeof ResizeObserver === "undefined"
      ? null
      : new ResizeObserver(scheduleFollow);
  sizeObserver?.observe(surface);

  /* ---- transport ---- */

  socket.addEventListener("open", () => onState("connecting"));

  socket.addEventListener("message", (event) => {
    const chunk = new Uint8Array(event.data as ArrayBuffer);
    for (const frame of reader.push(chunk)) {
      // Anything that only paints is the renderer's, and is the same code a
      // recording of this session plays back through.
      if (renderer.handle(frame)) {
        if (frame.magic === "HELO") {
          const size = readHelo(frame.payload);
          const first = !remote.width;
          if (size) remote = size;
          onState("connected");
          // The window may have changed while the session was starting.
          if (first) scheduleFollow();
        }
        continue;
      }

      switch (frame.magic) {
        case "CLIP": {
          receiveClipboard(frame.payload);
          break;
        }

        case "WARN": {
          // A condition the session survives. The code is stable so the UI can
          // explain it in the viewer's language.
          onNotice?.(new TextDecoder().decode(frame.payload));
          break;
        }

        // Comes ahead of the error it is about.
        case "LOST": {
          lost = true;
          break;
        }

        case "CERT": {
          const change = readCertificateChange(frame.payload);
          if (change) onCertificateChanged?.(change);
          break;
        }

        case "ERRR": {
          onState("failed", new TextDecoder().decode(frame.payload));
          break;
        }

        case "BYE ": {
          onState("closed");
          break;
        }

        default:
          break;
      }
    }
  });

  socket.addEventListener("close", (event) => {
    // A bare "closed" tells nobody anything; the close code and reason are the
    // only clue when the session ends without an error frame.
    // Without a word from the bridge it is Termix that went away, or the
    // network to it.
    if (event.code === 1006 || event.code === 1001 || event.code === 1012)
      lost = true;
    onState(
      "closed",
      `websocket closed (${event.code}${event.reason ? `: ${event.reason}` : ""})`,
    );
  });

  // An error event says nothing, and a close always follows and does.

  return {
    close() {
      closed = true;
      sizeObserver?.disconnect();
      if (settle !== null) clearTimeout(settle);
      releaseAll();
      surface.removeEventListener("pointermove", onPointerMove);
      surface.removeEventListener("pointerdown", onPointerDown);
      surface.removeEventListener("pointerup", onPointerUp);
      surface.removeEventListener("wheel", onWheel);
      surface.removeEventListener("contextmenu", onContextMenu);
      surface.removeEventListener("keydown", onKeyDown);
      surface.removeEventListener("keyup", onKeyUp);
      surface.removeEventListener("blur", releaseAll);
      window.removeEventListener("blur", releaseAll);
      surface.removeEventListener("pointerdown", resumeAudio);
      surface.removeEventListener("keydown", resumeAudio);
      renderer.close();

      keyboardLock.release();

      // The cursor lives on the surface, which outlives this session.
      surface.style.cursor = "";

      worker.postMessage({ type: "close" });
      worker.terminate();
      canvas.remove();
      try {
        socket.close();
      } catch {
        // already closed
      }
    },
  };
}
