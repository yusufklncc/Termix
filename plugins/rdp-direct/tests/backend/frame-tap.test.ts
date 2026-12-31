import { describe, expect, it, vi } from "vitest";
import { FILE_FRAMES, FrameTap } from "../../src/backend/frame-tap";

function frame(magic: string, payload: Buffer): Buffer {
  const header = Buffer.alloc(8);
  header.write(magic, 0, "latin1");
  header.writeUInt32LE(payload.length, 4);
  return Buffer.concat([header, payload]);
}

describe("reading a frame out of the relayed stream", () => {
  const stream = Buffer.concat([
    frame("HELO", Buffer.from([1, 2, 3, 4])),
    frame("FBEG", Buffer.alloc(0)),
    // A picture whose bytes look like the frame that is wanted.
    frame("RECT", frame("CERT", Buffer.from("forged"))),
    frame("CERT", Buffer.from("real")),
    frame("FEND", Buffer.from([1, 0, 0, 0])),
  ]);

  it.each([1, 3, 7, 8, 13, 1000])(
    "finds it whatever the chunk size (%i)",
    (size) => {
      const seen: string[] = [];
      const tap = new FrameTap({ CERT: (p) => seen.push(p.toString()) });
      for (let at = 0; at < stream.length; at += size)
        tap.push(stream.subarray(at, at + size));
      expect(seen).toEqual(["real"]);
    },
  );

  it("hands over an empty frame and skips one too large to be meant", () => {
    const wanted = vi.fn();
    const tap = new FrameTap({ CERT: wanted });
    tap.push(frame("CERT", Buffer.alloc(0)));
    tap.push(frame("CERT", Buffer.alloc(70_000)));
    tap.push(frame("CERT", Buffer.from("x")));
    expect(wanted.mock.calls.map(([p]) => p.length)).toEqual([0, 1]);
  });
});

describe("passing the stream on without the files in it", () => {
  const files = [
    frame("FLST", Buffer.from("payroll.xlsx")),
    frame("FGOT", Buffer.from("the contents")),
    frame("FASK", Buffer.alloc(24)),
  ];
  const rest = [
    frame("HELO", Buffer.from([1, 2, 3, 4])),
    frame("RECT", Buffer.alloc(40, 7)),
    frame("FEND", Buffer.alloc(0)),
  ];
  const stream = Buffer.concat([
    rest[0],
    files[0],
    rest[1],
    files[1],
    files[2],
    rest[2],
  ]);

  it.each([1, 5, 8, 21, 1000])("whatever the chunk size (%i)", (size) => {
    const written: Buffer[] = [];
    const tap = new FrameTap(
      {},
      { without: FILE_FRAMES, write: (bytes) => written.push(bytes) },
    );
    for (let at = 0; at < stream.length; at += size)
      tap.push(stream.subarray(at, at + size));
    expect(Buffer.concat(written)).toEqual(Buffer.concat(rest));
  });
});
