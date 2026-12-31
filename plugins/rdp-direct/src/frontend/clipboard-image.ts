/**
 * Pictures between a browser's clipboard, which holds PNG, and a Windows one,
 * which holds a DIB: a BMP without the file header.
 */

const FILE_HEADER_BYTES = 14;
const BI_BITFIELDS = 3;
const BI_ALPHABITFIELDS = 6;

/** Puts the file header back, which is all a browser needs to read a DIB. */
export function dibToBmp(dib: Uint8Array): Uint8Array<ArrayBuffer> | null {
  if (dib.length <= 40) return null;
  const view = new DataView(dib.buffer, dib.byteOffset, dib.byteLength);
  const headerBytes = view.getUint32(0, true);
  if (headerBytes < 40 || headerBytes >= dib.length) return null;
  const depth = view.getUint16(14, true);
  const compression = view.getUint32(16, true);
  const colors = view.getUint32(32, true);

  // The later headers have room for the masks; the first keeps them behind it.
  let masks = 0;
  if (headerBytes === 40 && compression === BI_BITFIELDS) masks = 12;
  if (headerBytes === 40 && compression === BI_ALPHABITFIELDS) masks = 16;
  const palette = (colors || (depth <= 8 ? 1 << depth : 0)) * 4;
  const pixels = FILE_HEADER_BYTES + headerBytes + masks + palette;
  if (pixels - FILE_HEADER_BYTES >= dib.length) return null;

  const bmp = new Uint8Array(FILE_HEADER_BYTES + dib.length);
  const out = new DataView(bmp.buffer);
  bmp.set([0x42, 0x4d]);
  out.setUint32(2, bmp.length, true);
  out.setUint32(10, pixels, true);
  bmp.set(dib, FILE_HEADER_BYTES);
  return bmp;
}

/** Rows from the bottom up, three bytes a pixel, padded to four. */
export function pixelsToDib(
  rgba: Uint8ClampedArray,
  width: number,
  height: number,
): Uint8Array<ArrayBuffer> {
  const stride = (width * 3 + 3) & ~3;
  const dib = new Uint8Array(40 + stride * height);
  const view = new DataView(dib.buffer);
  view.setUint32(0, 40, true);
  view.setInt32(4, width, true);
  view.setInt32(8, height, true);
  view.setUint16(12, 1, true);
  view.setUint16(14, 24, true);
  view.setUint32(20, stride * height, true);
  for (let y = 0; y < height; y++) {
    let from = (height - 1 - y) * width * 4;
    let to = 40 + y * stride;
    for (let x = 0; x < width; x++, from += 4, to += 3) {
      dib[to] = rgba[from + 2];
      dib[to + 1] = rgba[from + 1];
      dib[to + 2] = rgba[from];
    }
  }
  return dib;
}

async function through(
  bytes: Uint8Array,
  stream: CompressionStream | DecompressionStream,
): Promise<Uint8Array> {
  const piped = new Blob([bytes as Uint8Array<ArrayBuffer>])
    .stream()
    .pipeThrough(stream);
  return new Uint8Array(await new Response(piped).arrayBuffer());
}

/** What IDAT and CIMG carry: the size, then the DIB deflated. */
export async function packDib(dib: Uint8Array): Promise<Uint8Array> {
  const packed = await through(dib, new CompressionStream("deflate"));
  const out = new Uint8Array(4 + packed.length);
  new DataView(out.buffer).setUint32(0, dib.length, true);
  out.set(packed, 4);
  return out;
}

export async function unpackDib(payload: Uint8Array): Promise<Uint8Array> {
  return through(payload.subarray(4), new DecompressionStream("deflate"));
}

export async function packedDibToPng(
  payload: Uint8Array,
): Promise<Blob | null> {
  const bmp = dibToBmp(await unpackDib(payload));
  if (!bmp) return null;
  const bitmap = await createImageBitmap(
    new Blob([bmp], { type: "image/bmp" }),
  );
  const canvas = new OffscreenCanvas(bitmap.width, bitmap.height);
  canvas.getContext("2d")?.drawImage(bitmap, 0, 0);
  bitmap.close();
  return canvas.convertToBlob({ type: "image/png" });
}

export async function pngToPackedDib(png: Blob): Promise<Uint8Array> {
  const bitmap = await createImageBitmap(png);
  const { width, height } = bitmap;
  const context = new OffscreenCanvas(width, height).getContext("2d");
  if (!context) throw new Error("no canvas");
  // A DIB has no transparency: what shows through is paper, not black.
  context.fillStyle = "#fff";
  context.fillRect(0, 0, width, height);
  context.drawImage(bitmap, 0, 0);
  bitmap.close();
  return packDib(
    pixelsToDib(context.getImageData(0, 0, width, height).data, width, height),
  );
}
