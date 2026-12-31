import { attachKeyboardLock, type KeyboardLockState } from "./keyboard-lock.ts";
// Built separately and imported as a URL: esbuild does not understand Vite's
// new Worker(new URL(...)), and the decoder has to be off the main thread.
import decoderWorkerUrl from "./generated/rdp-decoder.worker.js?url";
import { encodeRdpFrame, readHelo, RdpFrameReader } from "./rdp-wire.ts";
import { packedDibToPng, pngToPackedDib } from "./clipboard-image.ts";
import { collectItems } from "./dropped-files.ts";
import {
  createFileClipboard,
  type FileActivity,
  type SavedFile,
} from "./rdp-files.ts";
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
  /** What is happening to files on the clipboard, or nothing any more. */
  onFiles?(activity: FileActivity | null): void;
  /** A file copied on the remote desktop, fetched and ready to save. */
  onFileSaved?(file: SavedFile): void;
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

/* How long the server gets to take in what was just put on its clipboard
 * before the paste that is for it. It says nothing when it has. */
const TEXT_SETTLE_MS = 60;
const FILES_SETTLE_MS = 250;
const IMAGE_SETTLE_MS = 120;
/* The browser's own paste event follows the key at once, or not at all. */
const PASTE_EVENT_MS = 80;

export interface RdpDirectHandle {
  close(): void;
  /** Fetches the files last copied on the remote desktop. */
  saveFiles(): void;
  dismissFiles(): void;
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
  onFiles,
  onFileSaved,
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
  // The same for files: a paste would wait for an answer that never comes.
  url.searchParams.set("files", "1");
  if (
    typeof CompressionStream !== "undefined" &&
    typeof OffscreenCanvas !== "undefined"
  )
    url.searchParams.set("images", "1");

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

  // The text both sides already have. Sending it again would replace what was
  // copied over there since: a picture, or a file.
  let sharedText: string | null = null;
  /*
   * Whether the remote clipboard is known to be the newer one: something was
   * copied over there that this side cannot see, or files were dropped here,
   * which the local clipboard knows nothing of. Holds until the viewer leaves
   * the window, which is what copying something else takes.
   */
  let remoteIsNewer = false;

  const sendText = (text: string): boolean => {
    if (!text || text === sharedText) return false;
    sharedText = text;
    send("CLIP", new TextEncoder().encode(text));
    return true;
  };

  /* ---- pictures ---- */

  /** The picture on offer to the remote desktop, until it is asked for. */
  let offeredImage: Blob | null = null;
  /** The picture both sides have, by size and first bytes. */
  let sharedImage = "";
  /*
   * Whether what is on the local clipboard may be new. Reading a picture makes
   * the browser encode it, so it is not done on every click: copying one takes
   * leaving the window.
   */
  let mayHaveChanged = true;

  const imageSignature = async (png: Blob) => {
    const digest = await crypto.subtle.digest(
      "SHA-256",
      await png.arrayBuffer(),
    );
    return new Uint8Array(digest).join();
  };

  const offerImage = async (png: Blob): Promise<boolean> => {
    const signature = await imageSignature(png);
    if (remoteIsNewer || signature === sharedImage) return false;
    sharedImage = signature;
    sharedText = null;
    offeredImage = png;
    send("IOFR", new Uint8Array(0));
    return true;
  };

  /** The remote desktop pastes the picture. No answer would hang it there. */
  const sendImage = async () => {
    try {
      if (!offeredImage) throw new Error("no picture");
      send("IDAT", await pngToPackedDib(offeredImage));
    } catch {
      send("IDAT", new Uint8Array(0));
    }
  };

  const readLocalImage = async (): Promise<Blob | null> => {
    const items = await navigator.clipboard.read();
    const item = items.find(({ types }) => types.includes("image/png"));
    return item ? item.getType("image/png") : null;
  };

  const receiveImage = async (payload: Uint8Array) => {
    remoteIsNewer = true;
    sharedText = null;
    try {
      const png = await packedDibToPng(payload);
      if (!png || closed) return;
      await navigator.clipboard.write([
        new ClipboardItem({ "image/png": png }),
      ]);
      // Read back, since the browser stores a picture of its own making: known
      // by that, it is not taken for one the viewer copied.
      const stored = await readLocalImage();
      if (stored) sharedImage = await imageSignature(stored);
    } catch {
      // Not focused, or not allowed: this one stays on the remote side.
    }
  };

  /* A copied file is the one thing a page is not told about: the clipboard
   * reads as empty. The remote menu's Paste stays grey then, with nothing on
   * screen to say why, so whoever opens it is told what does work. */
  const offerLocalClipboard = async (opensMenu: boolean) => {
    if (isFirefoxBrowser() || !navigator.clipboard?.readText) return;
    if (remoteIsNewer) return;
    const text = await navigator.clipboard.readText();
    if (remoteIsNewer) return;
    if (text) {
      sendText(text);
      return;
    }
    if (!mayHaveChanged) return;
    mayHaveChanged = opensMenu ? false : mayHaveChanged;
    const png = await readLocalImage().catch(() => null);
    if (png) {
      mayHaveChanged = false;
      await offerImage(png);
    } else if (opensMenu && offeredFiles === "") files.hint();
  };

  const sendClipboardToRemote = (opensMenu = false) => {
    // Denied permission or an unfocused document. Neither is worth
    // reporting: the session works, this one direction does not.
    offerLocalClipboard(opensMenu).catch(() => {});
  };

  const receiveClipboard = (payload: Uint8Array) => {
    const text = new TextDecoder().decode(payload);
    if (!text) return;
    sharedText = text;
    sharedImage = "";
    remoteIsNewer = false;
    if (!navigator.clipboard?.writeText) return;
    navigator.clipboard.writeText(text).catch(() => {});
  };

  /* ---- files ---- */

  const files = createFileClipboard({
    send: (magic, payload) => send(magic, payload),
    onActivity: (activity) => {
      if (!closed) onFiles?.(activity);
    },
    onSaved: (file) => {
      if (!closed) onFileSaved?.(file);
    },
  });

  /** Files already offered from the local clipboard, to offer them once. */
  let offeredFiles = "";

  const isFileDrag = (event: DragEvent) =>
    event.dataTransfer?.types.includes("Files") === true;

  const onDragOver = (event: DragEvent) => {
    if (!isFileDrag(event)) return;
    event.preventDefault();
    if (event.dataTransfer) event.dataTransfer.dropEffect = "copy";
  };

  const onDrop = (event: DragEvent) => {
    if (!isFileDrag(event) || !event.dataTransfer) return;
    // Without this the browser leaves Termix to open the file.
    event.preventDefault();
    surface.focus();
    void collectItems(event.dataTransfer)
      .then((items) => {
        if (!closed && files.offer(items)) remoteIsNewer = true;
      })
      // Gone from this computer between the drop and the reading.
      .catch(() => {});
  };

  /** Puts what a paste event carries on the remote clipboard, if it is new. */
  const takeFromPaste = async (data: DataTransfer | null): Promise<number> => {
    if (!data || remoteIsNewer) return 0;
    // A copied picture comes as a file the browser has just made up.
    const isPicture = (file: File) =>
      file.name === "image.png" && Date.now() - file.lastModified < 2000;
    const text = data.getData("text/plain");
    const picture = [...data.files].find(isPicture);
    const pasted = await collectItems(data, isPicture);

    if (pasted.length > 0) {
      const signature = pasted
        .map(
          ({ path, file }) =>
            `${path}/${file?.size ?? ""}/${file?.lastModified ?? ""}`,
        )
        .join("|");
      if (signature === offeredFiles) return 0;
      offeredFiles = signature;
      return files.offer(pasted) ? FILES_SETTLE_MS : 0;
    }
    offeredFiles = "";
    if (text) return sendText(text) ? TEXT_SETTLE_MS : 0;
    return picture && (await offerImage(picture)) ? IMAGE_SETTLE_MS : 0;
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
    sendClipboardToRemote(event.button === 2);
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

  /*
   * Ctrl+V waits until what it is to paste has arrived.
   *
   * The key is left to the browser, which answers with a paste event: the only
   * way a page is given copied files, and in Firefox the only way it is given
   * anything. The remote desktop gets the key after that.
   */
  const isMac = /mac/i.test(navigator.platform);
  let paste: {
    timer: ReturnType<typeof setTimeout>;
    released: boolean;
  } | null = null;

  const pressPaste = () => {
    if (!paste) return;
    const { released } = paste;
    paste = null;
    const key = (code: string, down: boolean) => {
      const event = rdpKeyEvent(code, down);
      if (event) send("KEYE", u16(event.flags, event.code));
    };
    // Let go of while it waited, Ctrl would be missing from it.
    const ctrl = heldKeys.has("ControlLeft") || heldKeys.has("ControlRight");
    if (!ctrl) key("ControlLeft", true);
    // A Mac pastes with Cmd, which is the Windows key over there. Let go after
    // Ctrl went down, not before: on its own it opens the Start menu.
    for (const meta of ["MetaLeft", "MetaRight"])
      if (heldKeys.delete(meta)) key(meta, false);
    key("KeyV", true);
    if (released || !ctrl) key("KeyV", false);
    else heldKeys.add("KeyV");
    if (!ctrl) key("ControlLeft", false);
  };

  const pasteIn = (ms: number) => {
    if (!paste) return;
    clearTimeout(paste.timer);
    paste.timer = setTimeout(pressPaste, ms);
  };

  const onPaste = (event: ClipboardEvent) => {
    event.preventDefault();
    const waiting = paste;
    // The event is here, so the key no longer goes without it.
    if (waiting) clearTimeout(waiting.timer);
    takeFromPaste(event.clipboardData)
      .catch(() => 0)
      .then((wait) => {
        if (waiting && paste === waiting) pasteIn(wait);
      });
  };

  const onKeyDown = (event: KeyboardEvent) => {
    const key = rdpKeyEvent(event.code, true);
    if (!key) return;
    const pastes =
      event.code === "KeyV" &&
      (isMac ? event.ctrlKey !== event.metaKey : event.ctrlKey) &&
      !event.shiftKey &&
      !event.altKey &&
      (isMac || !event.metaKey);
    if (pastes && !event.repeat) {
      pressPaste();
      paste = {
        timer: setTimeout(pressPaste, PASTE_EVENT_MS),
        released: false,
      };
      return;
    }
    event.preventDefault();
    if (paste) {
      if (event.repeat) return;
      // Typed after it, so it must not get there first.
      clearTimeout(paste.timer);
      pressPaste();
    }
    heldKeys.add(event.code);
    send("KEYE", u16(key.flags, key.code));
  };

  const onKeyUp = (event: KeyboardEvent) => {
    const key = rdpKeyEvent(event.code, false);
    if (!key) return;
    event.preventDefault();
    if (paste && event.code === "KeyV") {
      paste.released = true;
      return;
    }
    heldKeys.delete(event.code);
    send("KEYE", u16(key.flags, key.code));
  };

  /** A modifier held while focus leaves would otherwise stay down remotely. */
  const releaseAll = () => {
    if (paste) {
      clearTimeout(paste.timer);
      paste = null;
    }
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
  const onLeave = () => {
    remoteIsNewer = false;
    mayHaveChanged = true;
  };
  // Back from another window, before the click that opens a menu there.
  const onReturn = () => {
    if (surface.contains(document.activeElement)) sendClipboardToRemote();
  };
  window.addEventListener("blur", onLeave);
  window.addEventListener("focus", onReturn);
  surface.addEventListener("paste", onPaste);
  surface.addEventListener("dragover", onDragOver);
  surface.addEventListener("drop", onDrop);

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

        case "CIMG": {
          void receiveImage(frame.payload);
          break;
        }

        case "IASK": {
          void sendImage();
          break;
        }

        case "FCAP": {
          files.onCapability(frame.payload);
          break;
        }

        case "FLST": {
          remoteIsNewer = true;
          files.onRemoteList(frame.payload);
          break;
        }

        case "FGOT": {
          files.onPiece(frame.payload);
          break;
        }

        case "FASK": {
          void files.onAsk(frame.payload);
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
    saveFiles: () => void files.save(),
    dismissFiles: () => files.dismiss(),
    close() {
      closed = true;
      files.close();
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
      window.removeEventListener("blur", onLeave);
      window.removeEventListener("focus", onReturn);
      surface.removeEventListener("paste", onPaste);
      surface.removeEventListener("dragover", onDragOver);
      surface.removeEventListener("drop", onDrop);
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
