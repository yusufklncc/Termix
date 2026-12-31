/** Frames larger than this are pictures; nothing read here comes close. */
const MAX_TAPPED_BYTES = 64 * 1024;
const HEADER_BYTES = 8;

/** Frames that carry copied files, by name or contents, and pictures. */
export const FILE_FRAMES: ReadonlySet<string> = new Set([
  "CIMG",
  "FLST",
  "FGOT",
  "FASK",
]);

/**
 * Reads the few frames meant for this side out of a stream it otherwise only
 * relays.
 *
 * The bytes go to the browser as they came. This follows the frame headers
 * past them and collects a payload only when its magic was asked for, so the
 * pictures are neither copied nor held up.
 *
 * It can also pass the stream on with some frames left out, for a reader that
 * must not have them.
 */
export class FrameTap {
  private header = Buffer.alloc(HEADER_BYTES);
  private headerFilled = 0;
  private remaining = 0;
  private wanted: ((payload: Buffer) => void) | null = null;
  private parts: Buffer[] = [];
  private skipping = false;
  private kept: Buffer[] = [];

  constructor(
    private readonly handlers: Record<string, (payload: Buffer) => void>,
    private readonly filtered?: {
      without: ReadonlySet<string>;
      write(bytes: Buffer): void;
    },
  ) {}

  push(chunk: Buffer): void {
    this.follow(chunk);
    if (this.kept.length === 0) return;
    this.filtered?.write(
      this.kept.length === 1 ? this.kept[0] : Buffer.concat(this.kept),
    );
    this.kept = [];
  }

  private follow(chunk: Buffer): void {
    let offset = 0;
    while (offset < chunk.length) {
      if (this.remaining === 0) {
        const take = Math.min(
          HEADER_BYTES - this.headerFilled,
          chunk.length - offset,
        );
        chunk.copy(this.header, this.headerFilled, offset, offset + take);
        this.headerFilled += take;
        offset += take;
        if (this.headerFilled < HEADER_BYTES) return;
        this.headerFilled = 0;
        this.remaining = this.header.readUInt32LE(4);
        const magic = this.header.toString("latin1", 0, 4);
        const handler = this.handlers[magic];
        this.skipping = this.filtered?.without.has(magic) ?? true;
        if (!this.skipping) this.kept.push(Buffer.from(this.header));
        this.wanted =
          handler && this.remaining <= MAX_TAPPED_BYTES ? handler : null;
        this.parts = [];
        if (this.remaining === 0) this.finish();
        continue;
      }

      const take = Math.min(this.remaining, chunk.length - offset);
      if (this.wanted)
        this.parts.push(Buffer.from(chunk.subarray(offset, offset + take)));
      if (!this.skipping) this.kept.push(chunk.subarray(offset, offset + take));
      this.remaining -= take;
      offset += take;
      if (this.remaining === 0) this.finish();
    }
  }

  private finish(): void {
    const handler = this.wanted;
    this.wanted = null;
    if (handler) handler(Buffer.concat(this.parts));
    this.parts = [];
  }
}
