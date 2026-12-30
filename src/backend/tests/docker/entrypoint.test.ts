import { execFileSync } from "node:child_process";
import fs from "node:fs";
import os from "node:os";
import path from "node:path";
import { afterEach, describe, expect, it } from "vitest";

const entrypoint = path.resolve(__dirname, "../../../../docker/entrypoint.sh");

/** A function from the entrypoint, as written there. */
function shellFunction(name: string): string {
  const text = fs.readFileSync(entrypoint, "utf8");
  const match = new RegExp(
    `^${name}\\(\\) \\{\\n[\\s\\S]*?\\n\\}\\n`,
    "m",
  ).exec(text);
  if (!match) throw new Error(`${name} not found in entrypoint.sh`);
  return match[0];
}

describe.skipIf(process.platform === "win32")("entrypoint chown_data", () => {
  let dir = "";

  afterEach(() => {
    if (dir) fs.rmSync(dir, { recursive: true, force: true });
  });

  it("leaves every plugin's data folder alone", () => {
    dir = fs.mkdtempSync(path.join(os.tmpdir(), "entrypoint-"));
    const data = path.join(dir, "data");
    const bin = path.join(dir, "bin");
    const log = path.join(dir, "chown.log");
    fs.mkdirSync(path.join(data, "plugin-data", "rec", "nested"), {
      recursive: true,
    });
    fs.mkdirSync(bin);
    fs.writeFileSync(path.join(data, "db.sqlite"), "");
    fs.writeFileSync(path.join(data, "plugin-data", "rec", "a.txt"), "");
    fs.writeFileSync(
      path.join(data, "plugin-data", "rec", "nested", "b.txt"),
      "",
    );
    fs.symlinkSync("/etc", path.join(data, "outside"));
    // A stand-in chown that only writes down what it was asked to change.
    fs.writeFileSync(
      path.join(bin, "chown"),
      `#!/bin/sh\nfor a in "$@"; do printf '%s\\n' "$a" >> "${log}"; done\n`,
      { mode: 0o755 },
    );

    execFileSync(
      "sh",
      [
        "-c",
        `${shellFunction("chown_data")}chown_data node:node "$1"`,
        "sh",
        data,
      ],
      { env: { ...process.env, PATH: `${bin}:${process.env.PATH}` } },
    );

    const args = fs.readFileSync(log, "utf8").trim().split("\n");
    expect(args).toContain("-h");
    expect(args).toContain("node:node");
    expect(args).toContain(data);
    expect(args).toContain(path.join(data, "db.sqlite"));
    expect(args).toContain(path.join(data, "outside"));
    expect(args).toContain(path.join(data, "plugin-data"));
    expect(
      args.filter((arg) =>
        arg.startsWith(path.join(data, "plugin-data") + path.sep),
      ),
    ).toEqual([]);
  });
});

describe.skipIf(process.platform === "win32")(
  "entrypoint chown_shipped",
  () => {
    let dir = "";

    afterEach(() => {
      if (dir) fs.rmSync(dir, { recursive: true, force: true });
    });

    function run(user: string, group: string): string[] {
      dir = fs.mkdtempSync(path.join(os.tmpdir(), "entrypoint-"));
      const html = path.join(dir, "html");
      const bin = path.join(dir, "bin");
      const log = path.join(dir, "chown.log");
      fs.mkdirSync(html);
      fs.mkdirSync(bin);
      fs.writeFileSync(path.join(html, "index.html"), "");
      fs.writeFileSync(
        path.join(bin, "chown"),
        `#!/bin/sh\nfor a in "$@"; do printf '%s\\n' "$a" >> "${log}"; done\n`,
        { mode: 0o755 },
      );
      execFileSync(
        "sh",
        [
          "-c",
          `${shellFunction("chown_shipped")}chown_shipped "$1" "$2" "$3"`,
          "sh",
          user,
          group,
          html,
        ],
        { env: { ...process.env, PATH: `${bin}:${process.env.PATH}` } },
      );
      return fs.existsSync(log)
        ? fs.readFileSync(log, "utf8").trim().split("\n")
        : [];
    }

    // Touching a file that is already right copies it out of the image.
    it("does not touch files that already have the right owner", () => {
      expect(run(String(process.getuid!()), String(process.getgid!()))).toEqual(
        [],
      );
    });

    it("hands over files that belong to someone else", () => {
      const args = run("54321", "54321");
      expect(args).toContain("54321:54321");
      expect(args).toContain(path.join(dir, "html", "index.html"));
    });
  },
);
