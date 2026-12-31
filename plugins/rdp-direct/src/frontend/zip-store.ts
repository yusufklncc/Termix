/**
 * A zip without compression.
 *
 * Several files copied at once have to reach the browser as one download: a
 * page that starts forty is stopped by the browser after the first, and a
 * folder would lose its shape. Stored rather than deflated because the bytes
 * are already here and the archive is only the envelope.
 */

const CRC_TABLE = Uint32Array.from({ length: 256 }, (_, n) => {
  let c = n;
  for (let k = 0; k < 8; k++) c = c & 1 ? 0xedb88320 ^ (c >>> 1) : c >>> 1;
  return c >>> 0;
});

/** Continues a CRC-32 over another piece; start from 0. */
export function crc32(crc: number, bytes: Uint8Array): number {
  let c = ~crc;
  for (let i = 0; i < bytes.length; i++)
    c = CRC_TABLE[(c ^ bytes[i]) & 0xff] ^ (c >>> 8);
  return ~c >>> 0;
}

export interface StoredFile {
  /** With forward slashes; a folder ends in one. */
  path: string;
  data: Blob;
  crc: number;
}

/** Sizes and offsets are 32 bits here, so the whole must stay below this. */
export const MAX_ZIP_BYTES = 0xf0000000;

export function storeZip(files: StoredFile[], now = new Date()): Blob {
  const time =
    (now.getHours() << 11) | (now.getMinutes() << 5) | (now.getSeconds() >> 1);
  const date =
    ((now.getFullYear() - 1980) << 9) |
    ((now.getMonth() + 1) << 5) |
    now.getDate();

  const parts: BlobPart[] = [];
  const directory: Uint8Array<ArrayBuffer>[] = [];
  let offset = 0;
  let directoryBytes = 0;

  for (const file of files) {
    const name = new TextEncoder().encode(file.path);
    // The fields both headers share, from "version needed" on.
    const common = new DataView(new ArrayBuffer(26));
    common.setUint16(0, 20, true);
    common.setUint16(2, 0x0800, true); // names are UTF-8
    common.setUint16(6, time, true);
    common.setUint16(8, date, true);
    common.setUint32(10, file.crc, true);
    common.setUint32(14, file.data.size, true);
    common.setUint32(18, file.data.size, true);
    common.setUint16(22, name.length, true);
    const shared = new Uint8Array(common.buffer);

    const local = new Uint8Array(30 + name.length);
    local.set([0x50, 0x4b, 3, 4]);
    local.set(shared, 4);
    local.set(name, 30);
    parts.push(local, file.data);

    const entry = new Uint8Array(46 + name.length);
    entry.set([0x50, 0x4b, 1, 2, 20, 0]);
    entry.set(shared, 6);
    new DataView(entry.buffer).setUint32(42, offset, true);
    entry.set(name, 46);
    directory.push(entry);

    directoryBytes += entry.length;
    offset += local.length + file.data.size;
  }

  const end = new DataView(new ArrayBuffer(22));
  end.setUint32(0, 0x06054b50, true);
  end.setUint16(8, files.length, true);
  end.setUint16(10, files.length, true);
  end.setUint32(12, directoryBytes, true);
  end.setUint32(16, offset, true);
  return new Blob([...parts, ...directory, end.buffer], {
    type: "application/zip",
  });
}
