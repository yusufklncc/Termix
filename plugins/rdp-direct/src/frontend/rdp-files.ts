import {
  crc32,
  MAX_ZIP_BYTES,
  storeZip,
  type StoredFile,
} from "./zip-store.ts";

/**
 * Files copied on one side and pasted on the other.
 *
 * The clipboard carries names and sizes; the contents are fetched in pieces by
 * whoever pastes. So a file offered to the remote desktop stays on this
 * computer until something there pastes it, and one copied there is fetched
 * only when the viewer asks to save it -- a page cannot put files on the
 * local clipboard.
 */

/**
 * One piece. The pictures share the connection, so a piece must not hold them
 * up for long on a slow link, while each costs a round trip on a fast one.
 */
const PIECE_BYTES = 256 * 1024;
/** RDP servers without huge file support are limited to this. */
export const MAX_FILE_BYTES = 0x7fffffff;
export const MAX_FILES = 1000;
/** Offers kept for a paste that is still running after another copy. */
const KEPT_OFFERS = 8;
/** Pieces folded into a Blob, which the browser may move out of memory. */
const FOLD_BYTES = 32 * 1024 * 1024;

const FLAG_DIRECTORY = 1;
const FLAG_SIZE_KNOWN = 2;

export interface RemoteFile {
  /** As the server gave it, with the folders it lies in. */
  path: string;
  size: number;
  sizeKnown: boolean;
  directory: boolean;
}

/** A file of this computer, or a folder when there is no file. */
export interface OfferedItem {
  /** With backslashes, as the other side writes it. */
  path: string;
  file: File | null;
}

export interface SavedFile {
  name: string;
  data: Blob;
}

export type FileActivity =
  /** Copied on the remote desktop; can be saved here. */
  | { kind: "available"; names: string[]; bytes: number }
  | { kind: "saving"; names: string[]; percent: number }
  | { kind: "save-failed"; names: string[]; tooLarge: boolean }
  /** On the remote clipboard, waiting to be pasted there. */
  | { kind: "offered"; names: string[] }
  | { kind: "sending"; names: string[]; percent: number }
  /** Not offered: too large, or too many. */
  | { kind: "not-offered"; names: string[] }
  /** Switched off for this host, or by the server itself. */
  | { kind: "unavailable"; names: string[] }
  /** Files copied here may be waiting; only Ctrl+V can bring them. */
  | { kind: "paste-hint"; names: string[] };

export function parseRemoteFiles(
  payload: Uint8Array,
): { listId: number; files: RemoteFile[] } | null {
  if (payload.length < 8) return null;
  const view = new DataView(
    payload.buffer,
    payload.byteOffset,
    payload.byteLength,
  );
  const listId = view.getUint32(0, true);
  const count = view.getUint32(4, true);
  const files: RemoteFile[] = [];
  let at = 8;
  for (let i = 0; i < count; i++) {
    if (at + 11 > payload.length) return null;
    const flags = view.getUint8(at + 8);
    const nameLength = view.getUint16(at + 9, true);
    if (at + 11 + nameLength > payload.length) return null;
    files.push({
      path: new TextDecoder().decode(
        payload.subarray(at + 11, at + 11 + nameLength),
      ),
      size:
        view.getUint32(at, true) + view.getUint32(at + 4, true) * 0x100000000,
      sizeKnown: (flags & FLAG_SIZE_KNOWN) !== 0,
      directory: (flags & FLAG_DIRECTORY) !== 0,
    });
    at += 11 + nameLength;
  }
  return { listId, files };
}

/**
 * A path fit for an archive or a download.
 *
 * The name comes from the remote machine, so nothing in it may lead out of
 * the folder it is unpacked in.
 */
export function safePath(path: string): string {
  const parts = path
    .split(/[\\/]+/)
    // eslint-disable-next-line no-control-regex
    .map((part) => part.replace(/[\u0000-\u001f:*?"<>|]/g, "_").trim())
    .filter((part) => part !== "" && part !== "." && part !== "..");
  return parts.join("/") || "file";
}

/** What was copied, rather than everything that lies in it. */
function topNames(files: { path: string }[]): string[] {
  return [...new Set(files.map((file) => safePath(file.path).split("/")[0]))];
}

function encodeOffer(offerId: number, items: OfferedItem[]): Uint8Array {
  // A folder is told by the separator it ends in.
  const names = items.map(({ path, file }) =>
    new TextEncoder().encode(file ? path : `${path}\\`),
  );
  const total = names.reduce((sum, name) => sum + 10 + name.length, 8);
  const out = new Uint8Array(total);
  const view = new DataView(out.buffer);
  view.setUint32(0, offerId, true);
  view.setUint32(4, items.length, true);
  let at = 8;
  items.forEach(({ file }, i) => {
    const size = file?.size ?? 0;
    view.setUint32(at, size >>> 0, true);
    view.setUint32(at + 4, Math.floor(size / 0x100000000), true);
    view.setUint16(at + 8, names[i].length, true);
    out.set(names[i], at + 10);
    at += 10 + names[i].length;
  });
  return out;
}

function u32(...values: number[]): Uint8Array {
  const out = new Uint8Array(values.length * 4);
  const view = new DataView(out.buffer);
  values.forEach((value, i) => view.setUint32(i * 4, value >>> 0, true));
  return out;
}

export function createFileClipboard({
  send,
  onActivity,
  onSaved,
}: {
  send(magic: string, payload: Uint8Array): void;
  onActivity(activity: FileActivity | null): void;
  onSaved(file: SavedFile): void;
}) {
  /* ---- from here to there ---- */

  const offers = new Map<number, OfferedItem[]>();
  /** Until the server has said that it takes files, it does not. */
  let usable = false;
  const onCapability = (payload: Uint8Array) => {
    usable = payload[0] === 1;
  };
  let offerId = 0;
  /** How far each file of the offer being pasted has been read. */
  let sent = new Map<number, number>();
  let sendingOffer = 0;

  /** Returns whether anything was put on the remote clipboard. */
  const offer = (items: OfferedItem[]): boolean => {
    if (items.length === 0) return false;
    if (!usable) {
      onActivity({ kind: "unavailable", names: topNames(items) });
      return false;
    }
    // All of it or none: a folder that arrives with files missing looks whole.
    const refused = items.filter(
      ({ path, file }) =>
        (file?.size ?? 0) > MAX_FILE_BYTES || path.length > 258,
    );
    if (refused.length > 0 || items.length > MAX_FILES) {
      onActivity({
        kind: "not-offered",
        names: topNames(refused.length > 0 ? refused : items),
      });
      return false;
    }
    offerId++;
    offers.set(offerId, items);
    for (const id of offers.keys())
      if (id <= offerId - KEPT_OFFERS) offers.delete(id);
    send("FOFR", encodeOffer(offerId, items));
    onActivity({ kind: "offered", names: topNames(items) });
    return true;
  };

  const answer = (streamId: number, bytes: Uint8Array | null) => {
    const payload = new Uint8Array(5 + (bytes?.length ?? 0));
    payload.set(u32(streamId));
    payload[4] = bytes ? 1 : 0;
    if (bytes) payload.set(bytes, 5);
    send("FDAT", payload);
  };

  const onAsk = async (payload: Uint8Array) => {
    if (payload.length < 24) return;
    const view = new DataView(payload.buffer, payload.byteOffset, 24);
    const [streamId, from, index, low, high, length] = [
      0, 4, 8, 12, 16, 20,
    ].map((at) => view.getUint32(at, true));
    const items = offers.get(from);
    const file = items?.[index]?.file;
    if (!items || !file) return answer(streamId, null);
    if (length === 0)
      return answer(
        streamId,
        u32(file.size, Math.floor(file.size / 0x100000000)),
      );

    const position = high * 0x100000000 + low;
    try {
      const piece = file.slice(position, position + length);
      answer(streamId, new Uint8Array(await piece.arrayBuffer()));
    } catch {
      // Deleted or changed on this computer since it was copied.
      return answer(streamId, null);
    }

    if (sendingOffer !== from) {
      sendingOffer = from;
      sent = new Map();
    }
    sent.set(
      index,
      Math.max(sent.get(index) ?? 0, Math.min(position + length, file.size)),
    );
    const total = items.reduce((sum, { file: f }) => sum + (f?.size ?? 0), 0);
    const done = [...sent.values()].reduce((sum, n) => sum + n, 0);
    const names = topNames(items);
    if (done >= total) {
      sendingOffer = 0;
      onActivity(null);
    } else
      onActivity({
        kind: "sending",
        names,
        percent: Math.floor((done * 100) / total),
      });
  };

  /* ---- from there to here ---- */

  let list: { listId: number; files: RemoteFile[] } | null = null;
  let saving: { listId: number; cancelled: boolean } | null = null;
  let streamId = 0;
  const waiting = new Map<number, (bytes: Uint8Array | null) => void>();

  const ask = (
    listId: number,
    index: number,
    position: number,
    length: number,
  ) =>
    new Promise<Uint8Array | null>((resolve) => {
      streamId = (streamId + 1) >>> 0;
      waiting.set(streamId, resolve);
      send(
        "FGET",
        u32(
          streamId,
          listId,
          index,
          position,
          Math.floor(position / 0x100000000),
          length,
        ),
      );
    });

  const release = (listId: number) => send("FREL", u32(listId));

  const showList = () =>
    onActivity(
      list
        ? {
            kind: "available",
            names: topNames(list.files),
            bytes: list.files.reduce((sum, file) => sum + file.size, 0),
          }
        : null,
    );

  /** Something was copied over there; no files if it cannot be carried. */
  const onRemoteList = (payload: Uint8Array) => {
    const next = parseRemoteFiles(payload);
    if (!next) return;
    if (list && saving?.listId !== list.listId) release(list.listId);
    list = next.files.length > 0 ? next : null;
    // Shown once the save that is running is done.
    if (!saving) showList();
  };

  const onPiece = (payload: Uint8Array) => {
    if (payload.length < 5) return;
    const id = new DataView(payload.buffer, payload.byteOffset).getUint32(
      0,
      true,
    );
    const resolve = waiting.get(id);
    waiting.delete(id);
    resolve?.(payload[4] ? payload.slice(5) : null);
  };

  const save = async () => {
    if (!list || saving) return;
    const { listId, files } = list;
    const job = { listId, cancelled: false };
    saving = job;
    const names = topNames(files);

    let failed = false;
    let tooLarge = false;
    const stored: StoredFile[] = [];
    try {
      const sizes: number[] = [];
      for (const [index, file] of files.entries()) {
        let size = file.directory ? 0 : file.size;
        if (!file.directory && !file.sizeKnown) {
          const answered = await ask(listId, index, 0, 0);
          if (!answered || answered.length < 8) throw new Error("no size");
          const view = new DataView(answered.buffer, answered.byteOffset);
          size =
            view.getUint32(0, true) + view.getUint32(4, true) * 0x100000000;
        }
        sizes.push(size);
      }
      const total = sizes.reduce((sum, size) => sum + size, 0);
      if (
        total > MAX_ZIP_BYTES ||
        sizes.some((size) => size > MAX_FILE_BYTES)
      ) {
        tooLarge = true;
        throw new Error("too large");
      }

      let done = 0;
      let shown = -1;
      const progress = () => {
        const percent = total ? Math.floor((done * 100) / total) : 100;
        if (percent === shown) return;
        shown = percent;
        onActivity({ kind: "saving", names, percent });
      };
      progress();

      for (const [index, file] of files.entries()) {
        const parts: BlobPart[] = [];
        let loose = 0;
        let crc = 0;
        for (let position = 0; position < sizes[index];) {
          const piece = await ask(
            listId,
            index,
            position,
            Math.min(PIECE_BYTES, sizes[index] - position),
          );
          if (job.cancelled) throw new Error("cancelled");
          // Fewer bytes than it said it had: a cut file must not look whole.
          if (!piece || piece.length === 0) throw new Error("no contents");
          crc = crc32(crc, piece);
          parts.push(piece as Uint8Array<ArrayBuffer>);
          position += piece.length;
          done += piece.length;
          loose += piece.length;
          if (loose >= FOLD_BYTES) {
            parts.splice(0, parts.length, new Blob(parts));
            loose = 0;
          }
          progress();
        }
        stored.push({
          path: safePath(file.path) + (file.directory ? "/" : ""),
          data: new Blob(parts),
          crc,
        });
      }
    } catch {
      failed = true;
    } finally {
      saving = null;
      release(listId);
      if (list?.listId === listId) list = null;
    }

    if (job.cancelled) return showList();
    if (failed) {
      onActivity({ kind: "save-failed", names, tooLarge });
      return;
    }
    showList();
    if (stored.length === 1 && !files[0].directory)
      onSaved({
        name: stored[0].path.split("/").pop() ?? "file",
        data: stored[0].data,
      });
    else
      onSaved({
        name: names.length === 1 ? `${names[0]}.zip` : "files.zip",
        data: storeZip(stored),
      });
  };

  /** Put away what is shown; a save that is running stops. */
  const dismiss = () => {
    if (saving) saving.cancelled = true;
    else if (list) {
      release(list.listId);
      list = null;
    }
    onActivity(null);
  };

  const close = () => {
    if (saving) saving.cancelled = true;
    for (const resolve of waiting.values()) resolve(null);
    waiting.clear();
    offers.clear();
  };

  /** Says how to bring files, unless something is being shown already. */
  const hint = () => {
    if (usable && !saving && !list && !sendingOffer)
      onActivity({ kind: "paste-hint", names: [] });
  };

  return {
    offer,
    onCapability,
    onAsk,
    onRemoteList,
    onPiece,
    save,
    dismiss,
    hint,
    close,
  };
}
