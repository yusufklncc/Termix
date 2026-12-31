import { MAX_FILES, type OfferedItem } from "./rdp-files.ts";

/**
 * What a drop or a paste carries, folders opened up.
 *
 * The transfer is emptied as soon as its event is over, so everything is taken
 * out of it at once and only then walked.
 */
export async function collectItems(
  data: DataTransfer,
  ignore: (file: File) => boolean = () => false,
): Promise<OfferedItem[]> {
  const roots = [...data.items]
    .filter((item) => item.kind === "file")
    .map((item) => ({
      entry: item.webkitGetAsEntry?.() ?? null,
      file: item.getAsFile(),
    }));

  const items: OfferedItem[] = [];
  const walk = async (entry: FileSystemEntry, parent: string) => {
    // One more than can be offered is enough to know that it is too many.
    if (items.length > MAX_FILES) return;
    const path = parent + entry.name;
    if (entry.isFile) {
      const file = await new Promise<File>((resolve, reject) =>
        (entry as FileSystemFileEntry).file(resolve, reject),
      );
      items.push({ path, file });
      return;
    }
    // Before what is in it: whoever pastes makes them in this order.
    items.push({ path, file: null });
    const reader = (entry as FileSystemDirectoryEntry).createReader();
    for (;;) {
      // Comes in portions, and only an empty one is the end.
      const portion = await new Promise<FileSystemEntry[]>((resolve, reject) =>
        reader.readEntries(resolve, reject),
      );
      if (portion.length === 0) break;
      for (const child of portion) await walk(child, `${path}\\`);
    }
  };

  for (const { entry, file } of roots) {
    if (entry?.isDirectory) await walk(entry, "");
    else if (file && !ignore(file)) items.push({ path: file.name, file });
  }
  return items;
}
