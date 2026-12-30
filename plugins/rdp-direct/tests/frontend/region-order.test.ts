/**
 * Regions and copies are painted in the order they arrived, while their
 * decoding is not held up by one another.
 *
 * A copy moves what is on the canvas. Run before the region ahead of it was
 * painted it moves the wrong pixels, and nothing sends those again.
 */
import { describe, expect, it, vi } from "vitest";
import { parseCopyRect } from "../../src/frontend/rdp-decode-policy";
import { createRdpRenderer } from "../../src/frontend/rdp-render";

function words(...values: number[]): ArrayBuffer {
  const view = new DataView(new ArrayBuffer(values.length * 2));
  values.forEach((value, index) => view.setUint16(index * 2, value, true));
  return view.buffer;
}

describe("a copy", () => {
  it("reads where from, how much and where to", () => {
    const payload = words(1, 58, 1920, 1022, 3, 40);
    expect(parseCopyRect(new DataView(payload), payload.byteLength)).toEqual({
      sourceX: 1,
      sourceY: 58,
      width: 1920,
      height: 1022,
      targetX: 3,
      targetY: 40,
    });
  });

  it("is refused when short or empty", () => {
    expect(parseCopyRect(new DataView(words(0, 0, 4)), 6)).toBeNull();
    expect(parseCopyRect(new DataView(words(0, 0, 0, 9, 0, 0)), 12)).toBeNull();
  });

  it("reaches the worker, on playback as in a session", () => {
    const worker = { postMessage: vi.fn() } as unknown as Worker;
    const renderer = createRdpRenderer({
      worker,
      surface: { style: { cursor: "" } },
    });
    const payload = new Uint8Array(words(0, 1, 2, 3, 4, 5));
    expect(renderer.handle({ magic: "CPYR", payload } as never)).toBe(true);
    expect(
      (worker.postMessage as ReturnType<typeof vi.fn>).mock.calls[0][0].type,
    ).toBe("copy");
  });
});

describe("the worker", () => {
  it("decodes regions side by side and paints everything in order", async () => {
    vi.stubGlobal("VideoDecoder", class {});
    vi.spyOn(self, "postMessage").mockImplementation(() => {});
    const finish: ((bitmap: unknown) => void)[] = [];
    vi.stubGlobal(
      "createImageBitmap",
      vi.fn(() => new Promise((resolve) => finish.push(resolve))),
    );
    await import("../../src/frontend/rdp-decoder.worker");
    const send = (data: unknown) =>
      (self.onmessage as (event: { data: unknown }) => unknown)({ data });
    const settle = () => new Promise((resolve) => setTimeout(resolve, 0));

    const drawImage = vi.fn();
    const canvas = { width: 64, height: 64, getContext: () => ({ drawImage }) };
    await send({ type: "init", canvas });
    await send({ type: "rectw", payload: words(1, 0, 0, 8, 8, 0) });
    await send({ type: "copy", payload: words(0, 8, 64, 56, 0, 0) });
    await send({ type: "rectw", payload: words(1, 0, 56, 64, 8, 0) });
    await settle();

    // Both pictures are already being decoded, and nothing is on screen yet.
    expect(finish).toHaveLength(2);
    expect(drawImage).not.toHaveBeenCalled();

    // The later one is ready first and still waits.
    const first = { close: vi.fn() };
    const second = { close: vi.fn() };
    finish[1](second);
    await settle();
    expect(drawImage).not.toHaveBeenCalled();

    finish[0](first);
    await settle();
    expect(drawImage.mock.calls).toEqual([
      [first, 0, 0],
      [canvas, 0, 8, 64, 56, 0, 0, 64, 56],
      [second, 0, 56],
    ]);
  });

  it("goes on after a region that cannot be decoded", async () => {
    vi.resetModules();
    vi.stubGlobal("VideoDecoder", class {});
    vi.spyOn(self, "postMessage").mockImplementation(() => {});
    vi.spyOn(console, "warn").mockImplementation(() => {});
    const good = { close: vi.fn() };
    vi.stubGlobal(
      "createImageBitmap",
      vi
        .fn()
        .mockRejectedValueOnce(new Error("broken"))
        .mockResolvedValueOnce(good),
    );
    await import("../../src/frontend/rdp-decoder.worker");
    const send = (data: unknown) =>
      (self.onmessage as (event: { data: unknown }) => unknown)({ data });
    const drawImage = vi.fn();
    await send({
      type: "init",
      canvas: { width: 64, height: 64, getContext: () => ({ drawImage }) },
    });
    await send({ type: "rectw", payload: words(1, 0, 0, 8, 8, 0) });
    await send({ type: "rectw", payload: words(1, 8, 8, 8, 8, 0) });
    await new Promise((resolve) => setTimeout(resolve, 0));
    expect(drawImage.mock.calls).toEqual([[good, 8, 8]]);
  });
});
