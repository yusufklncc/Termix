import { describe, expect, it, vi } from "vitest";
import { FrameTap } from "../../src/backend/frame-tap";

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
