/// <reference lib="webworker" />

/**
 * Decode and paint, off the main thread.
 *
 * The H.264 comes off the wire exactly as the RDP server encoded it, so the
 * only thing that touches a pixel in the whole path is the browser's own
 * hardware decoder. Rendering goes to an OffscreenCanvas here rather than the
 * main thread, so a slow frame cannot stall the UI.
 */

import { isKeyFrame, parseAvcFrame, type RdpRect } from "./rdp-wire.ts";
import {
  codecFromSps,
  isForeignFrameSize,
  rectHasArea,
  parseCopyRect,
  parseRectHeader,
  RECT_HEADER_BYTES,
  BYTES_PER_PIXEL,
  surfaceRegion,
} from "./rdp-decode-policy.ts";

type InboundMessage =
  | { type: "init"; canvas: OffscreenCanvas }
  | { type: "resize"; width: number; height: number }
  | { type: "avc"; payload: ArrayBuffer }
  | { type: "avcx"; payload: ArrayBuffer }
  | { type: "rect"; payload: ArrayBuffer }
  | { type: "rectw"; payload: ArrayBuffer }
  | { type: "copy"; payload: ArrayBuffer }
  | { type: "frame-end"; frameId?: number }
  | { type: "reset" }
  | { type: "close" };

type OutboundMessage =
  | { type: "ready" }
  /* Everything up to the end of this frame is on the canvas. */
  | { type: "painted"; frameId: number }
  | {
      type: "stats";
      decoded: number;
      painted: number;
      elapsedMs: number;
      drops: typeof drops;
      decoderState: string;
    }
  | { type: "error"; message: string }
  /* The browser cannot decode this stream. The bridge can decode it instead
   * and send pixels -- slower, but a picture. */
  | { type: "decoder-unusable" };

declare const self: DedicatedWorkerGlobalScope;

let canvas: OffscreenCanvas | null = null;
let ctx: OffscreenCanvasRenderingContext2D | null = null;
let decoder: VideoDecoder | null = null;
let configured = false;
let decodedCount = 0;
/*
 * Frames that arrived before the decoder finished configuring.
 *
 * Configuration is asynchronous, and the session's only key frame is its first
 * one. Dropping what arrives in that window loses the IDR, and every later
 * frame is a delta the decoder cannot start from -- so an idle desktop, which
 * sends nothing else for minutes, stays black forever. Held and replayed
 * instead.
 */
const pendingChunks: { payload: ArrayBuffer; aux: boolean }[] = [];
const MAX_PENDING_CHUNKS = 64;

/* How long a first picture may sit undelivered before the decoder is pushed.
 * Long enough that a session sending frames resolves on its own. */
const STUCK_FRAME_MS = 150;

/* How long software decoding gets to produce a picture before the session
 * falls back to letting the bridge decode. */
const SOFTWARE_GRACE_MS = 2500;

/* Why frames do not reach the canvas. Every rejection below is silent by
 * design -- a dropped frame is not an error -- which makes a black screen
 * impossible to explain without counting them. */
const drops = { unconfigured: 0, unparsed: 0, noKey: 0, decodeError: 0 };
/* Video frames only. The key-frame gate must not count painted rects: a
 * decoder that has not seen a key frame still cannot take a delta. */
let videoFrames = 0;
/*
 * A decoder accepts nothing but a key frame after configure() and after
 * flush(). Feeding it a delta there throws DataError and loses the stream, so
 * the state is tracked rather than inferred from the frame count.
 */
let needsKeyFrame = true;
let flushTimer: ReturnType<typeof setTimeout> | null = null;
/*
 * Which decoder implementation is in use.
 *
 * A hardware decoder can accept a stream, emit frames, and produce nothing but
 * a blank picture at a size it invented -- measured against a Windows host
 * encoding 1152x1136, which ffmpeg decodes correctly while the browser
 * reported 1280x720 and painted green. Unusual resolutions are where that
 * happens, and RDP produces them constantly because it aligns the desktop to
 * macroblocks rather than to a video standard.
 *
 * So hardware is tried first, and software is the fallback when no picture
 * arrives -- not the default, since decoding in software is the cost this path
 * exists to avoid.
 */
let softwareFallbackUsed = false;
let flushedOnce = false;
let lastCodec: string | null = null;
/*
 * The most recent key frame, kept so a decoder can be restarted.
 *
 * configure() and flush() both leave a decoder that will accept nothing but a
 * key frame, and RDP does not send one on request -- an idle desktop may go
 * minutes without another. Replaying the one already seen is what makes
 * reconfiguring viable at all.
 */
let lastKeyChunk: ArrayBuffer | null = null;

/**
 * Stands in for the rects of a frame that is decoded and never painted:
 * AVC444's auxiliary (chroma) view, which the bridge sends as AVCX.
 *
 * The two views of an AVC444 update are one H.264 sequence, so a luma picture
 * may reference a chroma one; the decoder has to see both or later pictures
 * decode against references it never had. Only the luma view is a picture a
 * browser can show. Compared by identity, so an ordinary frame with no rects
 * (paint everything) is never mistaken for it.
 */
const DECODE_ONLY: RdpRect[] = [];

/** Rects for the frame currently in flight, in submission order. */
const pendingRects: RdpRect[][] = [];

function post(message: OutboundMessage) {
  self.postMessage(message);
}

let gaveUp = false;
let softwareWatchdog: ReturnType<typeof setTimeout> | null = null;

function giveUpOnDecoding(reason: string) {
  if (gaveUp) return;
  gaveUp = true;
  if (softwareWatchdog !== null) {
    clearTimeout(softwareWatchdog);
    softwareWatchdog = null;
  }
  console.warn(`[rdp-direct] browser cannot decode this stream: ${reason}`);
  post({ type: "decoder-unusable" });
}

function paint(frame: VideoFrame) {
  const rects = pendingRects.shift();

  if (rects === DECODE_ONLY) {
    // The decoder produced it, so it is alive; there is just nothing to show.
    videoFrames++;
    frame.close();
    return;
  }

  if (
    softwareFallbackUsed &&
    isForeignFrameSize(
      { width: frame.displayWidth, height: frame.displayHeight },
      { width: canvas ? canvas.width : 0, height: canvas ? canvas.height : 0 },
    )
  ) {
    // Software failed the same way hardware did, so it is not the decoder
    // implementation -- this browser cannot decode this stream at all.
    frame.close();
    giveUpOnDecoding("software decoder also returned a foreign size");
    return;
  }

  if (
    !softwareFallbackUsed &&
    lastCodec &&
    isForeignFrameSize(
      { width: frame.displayWidth, height: frame.displayHeight },
      { width: canvas ? canvas.width : 0, height: canvas ? canvas.height : 0 },
    )
  ) {
    console.warn(
      `[rdp-direct] hardware decoder returned ${frame.displayWidth}x${frame.displayHeight} ` +
        `for a ${canvas?.width}x${canvas?.height} surface; switching to software`,
    );
    softwareFallbackUsed = true;
    configured = false;
    const codec = lastCodec;
    const before = videoFrames;
    frame.close();
    queueMicrotask(() => applyConfig(codec));
    softwareWatchdog = setTimeout(() => {
      softwareWatchdog = null;
      // The key frame was replayed into the reconfigured decoder, so this is a
      // fair verdict rather than a decoder that was never given anything.
      if (videoFrames === before)
        giveUpOnDecoding(
          "software decoder produced nothing from a replayed key frame",
        );
    }, SOFTWARE_GRACE_MS);
    return;
  }

  if (!ctx) {
    frame.close();
    return;
  }

  try {
    /*
     * The coded picture is not always the size of the surface. A server may
     * encode the desktop at a fixed resolution and still describe the update as
     * covering the whole surface -- measured against a Windows host encoding
     * 1280x720 for surfaces of 1126x1130 and 1684x1282 alike. Drawing that one
     * to one puts a fraction of the picture in the corner.
     *
     * So the rects, which are in surface coordinates, are mapped into the
     * picture through the ratio between the two. Where the sizes agree the
     * ratio is one and this is the same 1:1 copy as before.
     */
    const surface = {
      width: canvas ? canvas.width : frame.displayWidth,
      height: canvas ? canvas.height : frame.displayHeight,
    };
    const picture = {
      width: frame.displayWidth,
      height: frame.displayHeight,
    };

    // Padding sits to the right and below the desktop, so the surface is the
    // top-left region of the picture. Drawing the whole thing would stretch it.
    const region = surfaceRegion(picture, surface);

    if (!rects || rects.length === 0) {
      ctx.drawImage(
        frame,
        0,
        0,
        region.width,
        region.height,
        0,
        0,
        region.width,
        region.height,
      );
    } else {
      // The picture covers the whole surface; the rects say which parts of it
      // actually changed. Painting only those avoids redrawing stale areas.
      for (const rect of rects) {
        if (!rectHasArea(rect)) continue;
        const width = rect.right - rect.left;
        const height = rect.bottom - rect.top;
        ctx.drawImage(
          frame,
          rect.left,
          rect.top,
          width,
          height,
          rect.left,
          rect.top,
          width,
          height,
        );
      }
    }
    decodedCount++;
    videoFrames++;
  } finally {
    frame.close();
  }
}

/*
 * The bridge reports how fast the server produces frames; this reports how fast
 * they actually reach the canvas. The two differ when the decoder falls behind,
 * which is the failure a frame counter on the server side cannot show.
 *
 * Sampled on a timer rather than posted per frame: at 60fps a message per frame
 * is pure overhead on the thread whose latency this path exists to protect.
 */
/*
 * Painted regions, in the order the bridge sent them.
 *
 * Decoding an image is asynchronous, so an encoded region cannot simply be
 * painted where it arrives -- a later small update could overtake an earlier
 * large one and leave the older pixels on top. Chaining the painting keeps
 * them in order, and a raw region joins the same chain rather than jumping it.
 * So does a copy, which moves whatever the regions before it left behind.
 *
 * Only the painting waits its turn. Decoding starts on arrival, so several
 * regions of one update are decoded side by side.
 *
 * And what belongs to one frame is painted in one go. A dragged window is a
 * copy and the strips it uncovered: painted as each became ready, the window
 * moved first and dragged a stale edge behind it until the strips were
 * decoded.
 *
 * Ordering against video frames is not a concern: the two never cover the same
 * pixels. What the server encodes never reaches the bridge's own surface, so
 * what arrives here as a region is by construction what the video is not
 * carrying.
 */
let regionQueue: Promise<void> = Promise.resolve();

/* What has arrived of the current frame: each step resolves to its painting. */
let frameSteps: Promise<() => void>[] = [];
let frameTimer: ReturnType<typeof setTimeout> | null = null;

/* How long a region waits for the end of its frame. A bridge from before 1.2.1
 * sends some with no frame around them. */
const FRAME_END_MS = 32;

function addStep(step: Promise<() => void>) {
  // Reported when its turn comes; until then nobody is listening.
  step.catch(() => {});
  frameSteps.push(step);
  frameTimer ??= setTimeout(() => endFrame(), FRAME_END_MS);
}

function endFrame(frameId?: number) {
  if (frameTimer !== null) {
    clearTimeout(frameTimer);
    frameTimer = null;
  }
  if (frameSteps.length === 0) {
    // Nothing of its own to show, but what came before it still has to be.
    if (frameId !== undefined)
      regionQueue = regionQueue.then(() => post({ type: "painted", frameId }));
    return;
  }
  const steps = frameSteps;
  frameSteps = [];
  regionQueue = regionQueue.then(async () => {
    const ready = await Promise.allSettled(steps);
    // No await from here on: the browser shows the canvas between tasks, and
    // this is one.
    for (const step of ready) {
      try {
        if (step.status === "rejected") throw step.reason;
        step.value();
        decodedCount++;
      } catch (error) {
        console.warn(`[rdp-direct] could not paint a region: ${error}`);
      }
    }
    if (frameId !== undefined) post({ type: "painted", frameId });
  });
}

function enqueueRegion(payload: ArrayBuffer, encoded: boolean) {
  const header = parseRectHeader(
    new DataView(payload),
    payload.byteLength,
    encoded,
  );
  if (!header) return;
  const { left, top, width, height } = header;

  if (encoded) {
    /*
     * The browser decodes it, not this worker.
     *
     * That is the whole reason the bridge sends WebP rather than something it
     * would have to unpack here. createImageBitmap runs off this thread and
     * costs no JavaScript per pixel -- and per-pixel JavaScript on a
     * full-screen region is what stopped the tab answering once already.
     */
    const decoding = createImageBitmap(
      new Blob([new Uint8Array(payload, RECT_HEADER_BYTES)], {
        type: "image/webp",
      }),
    );
    addStep(
      decoding.then((bitmap) => () => {
        ctx?.drawImage(bitmap, left, top);
        bitmap.close();
      }),
    );
  } else {
    // The raw fallback is RGBA, which is what an ImageData holds, so the
    // pixels are wrapped rather than copied.
    const pixels = new Uint8ClampedArray(
      payload,
      RECT_HEADER_BYTES,
      width * height * BYTES_PER_PIXEL,
    );
    addStep(
      Promise.resolve(() => {
        ctx?.putImageData(new ImageData(pixels, width, height), left, top);
      }),
    );
  }
}

/** Moves pixels the canvas already shows. The source and target may overlap. */
function enqueueCopy(payload: ArrayBuffer) {
  const copy = parseCopyRect(new DataView(payload), payload.byteLength);
  if (!copy) return;
  const { sourceX, sourceY, width, height, targetX, targetY } = copy;
  addStep(
    Promise.resolve(() => {
      if (!ctx || !canvas) return;
      ctx.drawImage(
        canvas,
        sourceX,
        sourceY,
        width,
        height,
        targetX,
        targetY,
        width,
        height,
      );
    }),
  );
}

/**
 * The desktop has another size now.
 *
 * What was on screen is kept until the server has drawn the new one, instead
 * of a black flash. And the video starts over: the server begins a new stream
 * for the new size, while a picture of the old one still in the decoder would
 * be taken for a decoder that invents sizes.
 */
function resizeCanvas(width: number, height: number) {
  if (!canvas) return;
  const before =
    ctx && canvas.width > 0 && canvas.height > 0 && decodedCount > 0
      ? new OffscreenCanvas(canvas.width, canvas.height)
      : null;
  before?.getContext("2d")?.drawImage(canvas, 0, 0);
  canvas.width = width;
  canvas.height = height;
  if (before) ctx?.drawImage(before, 0, 0);

  if (decoder && decoder.state === "configured") decoder.reset();
  configured = false;
  needsKeyFrame = true;
  lastKeyChunk = null;
  pendingChunks.length = 0;
  pendingRects.length = 0;
  // It was waiting for a picture of the old size, which is not coming.
  if (flushTimer !== null) clearTimeout(flushTimer);
  flushTimer = null;
}

let statsAt = 0;
let statsPainted = 0;

function reportStats(now: number) {
  if (statsAt === 0) {
    statsAt = now;
    statsPainted = decodedCount;
    return;
  }
  const elapsed = now - statsAt;
  if (elapsed < 5000) return;

  post({
    type: "stats",
    decoded: decodedCount,
    painted: decodedCount - statsPainted,
    elapsedMs: elapsed,
    drops: { ...drops },
    decoderState: decoder ? decoder.state : "none",
  });
  statsAt = now;
  statsPainted = decodedCount;
}

/* The 5s stats window says nothing on an idle desktop, where a handful of
 * frames decide whether anything is ever drawn. This reports the first one
 * immediately, with the state that decided its fate. */

function decodeAvc(payload: ArrayBuffer, aux = false) {
  const parsed = parseAvcFrame(new Uint8Array(payload));
  if (!parsed || parsed.bitstream.length === 0) {
    drops.unparsed++;
    return;
  }

  // The configuration comes out of the stream, so it cannot happen until a
  // frame carrying an SPS arrives. Anything before that is held, not dropped:
  // the first frame is the one that makes every later frame decodable.
  if (!configured && !configureFromStream(parsed.bitstream)) {
    if (pendingChunks.length < MAX_PENDING_CHUNKS)
      pendingChunks.push({ payload, aux });
    else drops.unconfigured++;
    return;
  }

  if (!decoder || decoder.state !== "configured") {
    if (pendingChunks.length < MAX_PENDING_CHUNKS)
      pendingChunks.push({ payload, aux });
    else drops.unconfigured++;
    return;
  }

  const key = isKeyFrame(parsed.bitstream);
  // Until a key frame arrives the decoder has no reference to build on, so
  // delta chunks would only produce errors.
  if (needsKeyFrame && !key) {
    drops.noKey++;
    return;
  }

  if (key) {
    // The decoder can take deltas from here, and this frame is what restarts it
    // if it ever has to be reconfigured. Only a picture is kept for that: a
    // replayed one is painted.
    needsKeyFrame = false;
    if (!aux) lastKeyChunk = payload.slice(0);
  }

  pendingRects.push(aux ? DECODE_ONLY : parsed.rects);
  try {
    decoder.decode(
      new EncodedVideoChunk({
        type: key ? "key" : "delta",
        timestamp: performance.now() * 1000,
        data: parsed.bitstream,
      }),
    );
    /*
     * A Main-profile stream permits frame reordering, so the decoder may hold a
     * picture until the next one establishes display order. A remote desktop
     * nobody is touching never sends that next frame, and the first picture
     * would sit inside the decoder forever.
     *
     * Flushing forces it out, but it also resets the decoder: everything after
     * a flush is refused until another key frame arrives. So it waits to see
     * whether the stream resolves itself, and only steps in when the picture is
     * genuinely stuck -- which on a busy session never happens.
     */
    if (videoFrames === 0 && flushTimer === null) {
      flushTimer = setTimeout(() => {
        flushTimer = null;
        if (videoFrames > 0 || !decoder || decoder.state !== "configured")
          return;

        if (!flushedOnce) {
          flushedOnce = true;
          needsKeyFrame = true;
          decoder.flush().catch(() => {
            // A flush racing a reset is not a failure worth reporting.
          });
          return;
        }

        // Flushing did not produce a picture either, so the decoder itself is
        // the problem rather than the ordering.
        if (!softwareFallbackUsed && lastCodec) {
          softwareFallbackUsed = true;
          configured = false;
          applyConfig(lastCodec);
        }
      }, STUCK_FRAME_MS);
    }
  } catch {
    pendingRects.shift();
    drops.decodeError++;
    // Recoverable: the next key frame restarts the stream. Reporting it as a
    // session failure would close a session that is about to right itself.
    needsKeyFrame = true;
  }
}

function flushPending() {
  const held = pendingChunks.splice(0, pendingChunks.length);
  for (const chunk of held) decodeAvc(chunk.payload, chunk.aux);
}

function ensureDecoder() {
  if (decoder) return;

  decoder = new VideoDecoder({
    output: paint,
    error: (error) => {
      post({ type: "error", message: String(error) });
    },
  });
}

function configureFromStream(bitstream: Uint8Array): boolean {
  if (!decoder || configured) return configured;

  const codec = codecFromSps(bitstream);
  if (!codec) return false;

  lastCodec = codec;
  return applyConfig(codec);
}

function applyConfig(codec: string): boolean {
  if (!decoder) return false;
  try {
    // No description: that tells WebCodecs the stream is Annex B, which is what
    // the RDP graphics pipeline carries. optimizeForLatency keeps the decoder
    // from buffering frames it could already have shown.
    decoder.configure({
      codec,
      optimizeForLatency: true,
      ...(softwareFallbackUsed
        ? { hardwareAcceleration: "prefer-software" as const }
        : {}),
    });
    configured = true;
    needsKeyFrame = true;
    console.info(
      `[rdp-direct] decoder configured: ${codec}` +
        (softwareFallbackUsed ? " (software)" : ""),
    );
    queueMicrotask(() => {
      if (lastKeyChunk) decodeAvc(lastKeyChunk.slice(0));
      flushPending();
    });
    return true;
  } catch (error) {
    post({
      type: "error",
      message: `H.264 decoding is not available (${codec}): ${String(error)}`,
    });
    return false;
  }
}

self.onmessage = async (event: MessageEvent<InboundMessage>) => {
  const message = event.data;

  switch (message.type) {
    case "init": {
      canvas = message.canvas;
      ctx = canvas.getContext("2d");
      ensureDecoder();
      post({ type: "ready" });
      break;
    }

    case "resize": {
      // Assigning a canvas dimension clears it even when the value is
      // unchanged, so a repeated size must not reach the canvas.
      if (
        canvas &&
        (canvas.width !== message.width || canvas.height !== message.height)
      ) {
        resizeCanvas(message.width, message.height);
      }
      break;
    }

    /*
     * A decoded region from the bridge, for the parts of the screen the server
     * did not encode.
     * Painted straight onto the canvas: there is no decoder involved, so it
     * bypasses the video path entirely and does not disturb its key-frame
     * state.
     */
    case "rect":
    case "rectw": {
      enqueueRegion(message.payload, message.type === "rectw");
      break;
    }

    case "copy": {
      enqueueCopy(message.payload);
      break;
    }

    case "frame-end": {
      endFrame(message.frameId);
      break;
    }

    case "avc": {
      reportStats(performance.now());
      decodeAvc(message.payload);
      break;
    }

    case "avcx": {
      decodeAvc(message.payload, true);
      break;
    }

    /*
     * Back to the state a fresh session starts in.
     *
     * Playback seeking backwards needs this: the stream describes changes to a
     * picture, so reaching an earlier moment means replaying from the start,
     * and replaying into a decoder holding the later state gives it deltas
     * against a picture that no longer applies.
     */
    case "reset": {
      try {
        decoder?.close();
      } catch {
        // already closed
      }
      decoder = null;
      configured = false;
      lastCodec = null;
      needsKeyFrame = true;
      lastKeyChunk = null;
      softwareFallbackUsed = false;
      flushedOnce = false;
      gaveUp = false;
      pendingChunks.length = 0;
      pendingRects.length = 0;
      regionQueue = Promise.resolve();
      frameSteps = [];
      if (frameTimer !== null) {
        clearTimeout(frameTimer);
        frameTimer = null;
      }
      if (flushTimer) {
        clearTimeout(flushTimer);
        flushTimer = null;
      }
      if (softwareWatchdog) {
        clearTimeout(softwareWatchdog);
        softwareWatchdog = null;
      }
      if (ctx && canvas) {
        ctx.clearRect(0, 0, canvas.width, canvas.height);
      }
      break;
    }

    case "close": {
      try {
        decoder?.close();
      } catch {
        // already closed
      }
      decoder = null;
      configured = false;
      break;
    }
  }
};
