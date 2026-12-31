import { describe, expect, it } from "vitest";
import { dibToBmp, pixelsToDib } from "../../src/frontend/clipboard-image";

function dib(
  header: number,
  depth: number,
  compression: number,
  extra: number,
) {
  const out = new Uint8Array(header + extra + 16);
  const view = new DataView(out.buffer);
  view.setUint32(0, header, true);
  view.setUint16(14, depth, true);
  view.setUint32(16, compression, true);
  return out;
}
const pixelsAt = (bmp: Uint8Array | null) =>
  bmp && new DataView(bmp.buffer).getUint32(10, true);

describe("a picture from a Windows clipboard", () => {
  it.each([
    ["24 bits", dib(40, 24, 0, 0), 54],
    ["32 bits with masks behind the header", dib(40, 32, 3, 12), 66],
    ["32 bits with masks in the header", dib(124, 32, 3, 0), 138],
    ["a palette", dib(40, 8, 0, 1024), 1078],
  ])("says where its pixels are: %s", (_, bytes, at) => {
    const bmp = dibToBmp(bytes);
    expect(pixelsAt(bmp)).toBe(at);
    expect(String.fromCharCode(bmp![0], bmp![1])).toBe("BM");
  });

  it("is refused when it cannot be one", () => {
    expect(dibToBmp(new Uint8Array(20))).toBeNull();
    expect(dibToBmp(dib(40, 8, 0, 0))).toBeNull();
    expect(dibToBmp(new Uint8Array(200))).toBeNull();
  });
});

describe("a picture for a Windows clipboard", () => {
  it("is written from the bottom up, in blue, green, red", () => {
    // Red over blue, one pixel wide.
    const out = pixelsToDib(
      new Uint8ClampedArray([255, 0, 0, 255, 0, 0, 255, 255]),
      1,
      2,
    );
    expect([...out.slice(40)]).toEqual([255, 0, 0, 0, 0, 0, 255, 0]);
  });
});
