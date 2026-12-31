/**
 * The desktop changes size in the middle of a session.
 *
 * What is on screen stays until the server has drawn the new size, and the
 * video starts over: a picture of the old size coming out of the decoder
 * afterwards reads as a decoder that invents sizes, which ends hardware
 * decoding for the rest of the session.
 */
import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";

/** SPS (Main, 3.1) and one slice, as an AVCF payload with no rects. */
function avc(sliceType: number, mark = 1): ArrayBuffer {
  const stream = [
    ...(sliceType === 5 ? [0, 0, 0, 1, 0x67, 77, 0, 31, 0] : []),
    ...[0, 0, 0, 1, 0x60 | sliceType, 1, 2, mark],
  ];
  return new Uint8Array([...new Array(12).fill(0), ...stream]).buffer;
}

const decoder = {
  state: "unconfigured",
  configure: vi.fn(() => (decoder.state = "configured")),
  reset: vi.fn(() => (decoder.state = "unconfigured")),
  decode: vi.fn(),
  close: vi.fn(),
  flush: vi.fn(async () => {}),
};
let output: (frame: unknown) => void;
const drawImage = vi.fn();
const canvas = { width: 640, height: 480, getContext: () => ({ drawImage }) };
const send = async (data: unknown) => {
  await (self.onmessage as (event: { data: unknown }) => unknown)({ data });
  await new Promise((resolve) => setTimeout(resolve, 0));
};

beforeEach(async () => {
  vi.resetModules();
  vi.clearAllMocks();
  decoder.state = "unconfigured";
  Object.assign(canvas, { width: 640, height: 480 });
  vi.spyOn(self, "postMessage").mockImplementation(() => {});
  vi.spyOn(console, "info").mockImplementation(() => {});
  vi.stubGlobal(
    "VideoDecoder",
    vi.fn(function (this: unknown, init: { output: typeof output }) {
      output = init.output;
      return decoder;
    }),
  );
  vi.stubGlobal(
    "EncodedVideoChunk",
    class {
      constructor(init: object) {
        Object.assign(this, init);
      }
    },
  );
  vi.stubGlobal(
    "OffscreenCanvas",
    class {
      kept = true;
      getContext = () => ({ drawImage: vi.fn() });
    },
  );
  await import("../../src/frontend/rdp-decoder.worker");
  await send({ type: "init", canvas });
  await send({ type: "avc", payload: avc(5) });
  output({ displayWidth: 640, displayHeight: 480, close: vi.fn() });
  drawImage.mockClear();
  decoder.decode.mockClear();
});
afterEach(() => vi.unstubAllGlobals());

describe("a desktop of another size", () => {
  it("keeps the old picture until the new one is drawn", async () => {
    await send({ type: "resize", width: 800, height: 600 });
    expect(canvas).toMatchObject({ width: 800, height: 600 });
    expect(drawImage).toHaveBeenCalledTimes(1);
    expect(drawImage.mock.calls[0][0]).toMatchObject({ kept: true });
  });

  it("starts the video over with the next key frame", async () => {
    await send({ type: "resize", width: 800, height: 600 });
    expect(decoder.reset).toHaveBeenCalledTimes(1);

    await send({ type: "avc", payload: avc(5, 8) });
    await send({ type: "avc", payload: avc(1, 9) });
    const decoded = decoder.decode.mock.calls.map(
      ([chunk]: unknown[]) => (chunk as { data: Uint8Array }).data.at(-1),
    );
    // The old key frame is not among them: replayed, it would be painted.
    expect(new Set(decoded)).toEqual(new Set([8, 9]));
    expect(decoded.at(-1)).toBe(9);
  });

  it("leaves everything alone when the size is the same", async () => {
    await send({ type: "resize", width: 640, height: 480 });
    expect(decoder.reset).not.toHaveBeenCalled();
    expect(drawImage).not.toHaveBeenCalled();
  });
});
