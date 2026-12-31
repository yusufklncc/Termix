import { afterEach, beforeEach, describe, expect, it } from "vitest";
import {
  createFileClipboard,
  parseRemoteFiles,
  safePath,
  type FileActivity,
  type SavedFile,
} from "../../src/frontend/rdp-files";
import { crc32, storeZip } from "../../src/frontend/zip-store";

const bytes = (text: string) => new TextEncoder().encode(text);
const words = (...values: number[]) =>
  new Uint8Array(new Uint32Array(values).buffer);

const offered = (...files: File[]) =>
  files.map((file) => ({ path: file.name, file }));

interface Entry {
  path: string;
  data?: Uint8Array;
  directory?: boolean;
  unknownSize?: boolean;
}

function listOf(listId: number, entries: Entry[]): Uint8Array {
  const out = [...words(listId, entries.length)];
  for (const entry of entries) {
    const name = bytes(entry.path);
    const size = entry.unknownSize ? 0 : (entry.data?.length ?? 0);
    out.push(...words(size, 0));
    out.push((entry.directory ? 1 : 0) | (entry.unknownSize ? 0 : 2));
    out.push(name.length & 0xff, name.length >> 8, ...name);
  }
  return new Uint8Array(out);
}

let sent: { magic: string; payload: Uint8Array }[];
let activity: (FileActivity | null)[];
let saved: SavedFile[];
let clipboard: ReturnType<typeof createFileClipboard>;
/** What the pretend server holds, by list. */
let server: Map<number, Entry[]>;

beforeEach(() => {
  sent = [];
  activity = [];
  saved = [];
  server = new Map();
  clipboard = createFileClipboard({
    onActivity: (next) => activity.push(next),
    onSaved: (file) => saved.push(file),
    send: (magic, payload) => {
      sent.push({ magic, payload });
      if (magic !== "FGET") return;
      const [stream, listId, index, low, , length] = new Uint32Array(
        payload.slice().buffer,
      );
      const data = server.get(listId)?.[index].data;
      const piece = !data
        ? null
        : length === 0
          ? words(data.length, 0)
          : data.subarray(low, low + length);
      queueMicrotask(() =>
        clipboard.onPiece(
          new Uint8Array([...words(stream), piece ? 1 : 0, ...(piece ?? [])]),
        ),
      );
    },
  });
});
beforeEach(() => clipboard.onCapability(new Uint8Array([1])));
afterEach(() => clipboard.close());

const copyThere = (listId: number, entries: Entry[]) => {
  server.set(listId, entries);
  clipboard.onRemoteList(listOf(listId, entries));
};
const text = async (file: SavedFile) => await file.data.text();
const released = () =>
  sent.filter((f) => f.magic === "FREL").map((f) => f.payload[0]);

describe("a file copied on the remote desktop", () => {
  it("is fetched only when it is asked for, and whole", async () => {
    const data = new Uint8Array(700_000).map((_, i) => i * 7);
    copyThere(1, [{ path: "a.bin", data }]);
    expect(activity.at(-1)).toEqual({
      kind: "available",
      names: ["a.bin"],
      bytes: 700_000,
    });
    expect(sent).toHaveLength(0);

    await clipboard.save();
    expect(sent.filter((f) => f.magic === "FGET")).toHaveLength(3);
    expect(saved[0].name).toBe("a.bin");
    expect(new Uint8Array(await saved[0].data.arrayBuffer())).toEqual(data);
    expect(released()).toEqual([1]);
  });

  it("asks for the size when the server did not say", async () => {
    copyThere(1, [{ path: "a.txt", data: bytes("hello"), unknownSize: true }]);
    await clipboard.save();
    expect(await text(saved[0])).toBe("hello");
  });

  it("comes as one archive when it is a folder", async () => {
    copyThere(1, [
      { path: "docs", directory: true },
      { path: "docs\\a.txt", data: bytes("A") },
      { path: "docs\\empty.txt", data: bytes("") },
    ]);
    await clipboard.save();
    expect(saved).toHaveLength(1);
    expect(saved[0].name).toBe("docs.zip");
    const zip = await text(saved[0]);
    for (const name of ["docs/", "docs/a.txt", "docs/empty.txt"])
      expect(zip).toContain(name);
  });

  it("is not saved half when the contents stop coming", async () => {
    copyThere(1, [{ path: "a.txt", data: bytes("hello") }]);
    server.clear();
    await clipboard.save();
    expect(saved).toHaveLength(0);
    expect(activity.at(-1)).toMatchObject({
      kind: "save-failed",
      tooLarge: false,
    });
  });

  it("goes on being saved while something else is copied", async () => {
    copyThere(1, [{ path: "a.txt", data: bytes("first") }]);
    const saving = clipboard.save();
    copyThere(2, [{ path: "b.txt", data: bytes("second") }]);
    await saving;
    expect(await text(saved[0])).toBe("first");
    // And the newer one is on offer afterwards.
    expect(activity.at(-1)).toMatchObject({ names: ["b.txt"] });
    await clipboard.save();
    expect(await text(saved[1])).toBe("second");
    expect(released()).toEqual([1, 2]);
  });

  it("stops when the viewer cancels", async () => {
    copyThere(1, [{ path: "a.bin", data: new Uint8Array(900_000) }]);
    const saving = clipboard.save();
    clipboard.dismiss();
    await saving;
    expect(saved).toHaveLength(0);
    expect(activity.at(-1)).toBeNull();
    expect(released()).toEqual([1]);
  });

  it("refuses a broken list", () => {
    expect(parseRemoteFiles(words(1, 5))).toBeNull();
    expect(parseRemoteFiles(new Uint8Array(3))).toBeNull();
  });

  it("cannot be named out of the folder it is unpacked in", () => {
    expect(safePath("..\\..\\C:\\Windows\\x.dll")).toBe("C_/Windows/x.dll");
    expect(safePath("/etc/passwd")).toBe("etc/passwd");
    expect(safePath("..")).toBe("file");
  });
});

describe("a file offered to the remote desktop", () => {
  const ask = (stream: number, offer: number, low: number, length: number) =>
    clipboard.onAsk(words(stream, offer, 0, low, 0, length));
  const answers = () =>
    sent
      .filter((f) => f.magic === "FDAT")
      .map((f) => [f.payload[0], f.payload[4], [...f.payload.slice(5)]]);

  it("is handed over in the pieces the server asks for", async () => {
    expect(clipboard.offer(offered(new File(["hello"], "ş.txt")))).toBe(true);
    const offer = sent[0].payload;
    expect(offer.slice(0, 16)).toEqual(words(1, 1, 5, 0));
    expect(new TextDecoder().decode(offer.slice(18))).toBe("ş.txt");

    await ask(7, 1, 0, 0);
    await ask(8, 1, 0, 3);
    expect(activity.at(-1)).toMatchObject({ kind: "sending", percent: 60 });
    await ask(9, 1, 3, 100);
    expect(answers()).toEqual([
      [7, 1, [...words(5, 0)]],
      [8, 1, [...bytes("hel")]],
      [9, 1, [...bytes("lo")]],
    ]);
    expect(activity.at(-1)).toBeNull();
  });

  it("stays readable for a paste that runs while another is copied", async () => {
    clipboard.offer(offered(new File(["old"], "a")));
    clipboard.offer(offered(new File(["new"], "a")));
    await ask(1, 1, 0, 3);
    await ask(2, 2, 0, 3);
    await ask(3, 99, 0, 3);
    expect(answers()).toEqual([
      [1, 1, [...bytes("old")]],
      [2, 1, [...bytes("new")]],
      [3, 0, [...bytes("")]],
    ]);
  });

  it("takes a folder with what lies in it, or not at all", async () => {
    const inside = { path: "docs\\a.txt", file: new File(["A"], "a.txt") };
    expect(clipboard.offer([{ path: "docs", file: null }, inside])).toBe(true);
    const names = new TextDecoder("latin1").decode(sent[0].payload);
    expect(names).toContain("docs\\\u0001");
    expect(names).toContain("docs\\a.txt");
    expect(activity.at(-1)).toEqual({ kind: "offered", names: ["docs"] });

    const huge = new File([], "b.iso");
    Object.defineProperty(huge, "size", { value: 3e9 });
    expect(
      clipboard.offer([
        { path: "docs", file: null },
        inside,
        { path: "docs\\b.iso", file: huge },
      ]),
    ).toBe(false);
  });

  it("is not announced to a host that takes no files", () => {
    clipboard.onCapability(new Uint8Array([0]));
    expect(clipboard.offer(offered(new File(["x"], "a")))).toBe(false);
    expect(sent).toHaveLength(0);
    expect(activity.at(-1)).toMatchObject({ kind: "unavailable" });
    clipboard.hint();
    expect(activity).toHaveLength(1);
  });

  it("says so when there is nothing it can offer", () => {
    const huge = new File([], "big.iso");
    Object.defineProperty(huge, "size", { value: 3e9 });
    expect(clipboard.offer(offered(huge))).toBe(false);
    expect(sent).toHaveLength(0);
    expect(activity.at(-1)).toEqual({
      kind: "not-offered",
      names: ["big.iso"],
    });
  });
});

describe("the archive", () => {
  it("has the checksum and the offsets a reader looks for", async () => {
    // The standard check value.
    expect(crc32(0, bytes("123456789"))).toBe(0xcbf43926);
    expect(crc32(crc32(0, bytes("1234")), bytes("56789"))).toBe(0xcbf43926);

    const zip = await storeZip([
      { path: "a", data: new Blob(["xyz"]), crc: crc32(0, bytes("xyz")) },
      { path: "b", data: new Blob(["q"]), crc: crc32(0, bytes("q")) },
    ]).arrayBuffer();
    const view = new DataView(zip);
    const end = zip.byteLength - 22;
    expect(view.getUint32(end, true)).toBe(0x06054b50);
    expect(view.getUint16(end + 10, true)).toBe(2);
    let at = view.getUint32(end + 16, true);
    for (const data of ["xyz", "q"]) {
      expect(view.getUint32(at, true)).toBe(0x02014b50);
      const local = view.getUint32(at + 42, true);
      expect(view.getUint32(local, true)).toBe(0x04034b50);
      const start = local + 30 + view.getUint16(local + 26, true);
      expect(
        new TextDecoder().decode(zip.slice(start, start + data.length)),
      ).toBe(data);
      at += 46 + view.getUint16(at + 28, true);
    }
    expect(at).toBe(end);
  });
});
