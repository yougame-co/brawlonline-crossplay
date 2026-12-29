// A relocatable source bundle; vendor/libjuice contains the exact patched MPL sources we build.
import fs from "node:fs/promises";
import path from "node:path";
import { fileURLToPath } from "node:url";

const here = path.dirname(fileURLToPath(import.meta.url));
const outArg = process.argv[2];
if (!outArg || process.argv.length !== 3) throw new Error("Usage: node bundle.mjs <out folder>");
const out = path.resolve(outArg);
if (out === here || out.startsWith(here + path.sep) || here.startsWith(out + path.sep))
  throw new Error("Output must be outside the source folder");
await fs.mkdir(out, { recursive: true });
const realHere = await fs.realpath(here), realOut = await fs.realpath(out);
if (realHere === realOut || realOut.startsWith(realHere + path.sep) || realHere.startsWith(realOut + path.sep))
  throw new Error("Output must be outside the source folder");
for (const entry of await fs.readdir(here, { withFileTypes: true })) {
  if (["src", "third_party", "tests"].includes(entry.name) ||
      /\.(h|hpp|mjs|md|txt)$/.test(entry.name) && entry.isFile()) {
    await fs.cp(path.join(here, entry.name), path.join(out, entry.name),
      { recursive: true, filter: from => !path.basename(from).startsWith("build.") });
  }
}
for (const license of [path.join(here, "LICENSE"), path.resolve(here, "../LICENSE")]) {
  if (await fs.stat(license).then(s => s.isFile(), () => false)) {
    await fs.copyFile(license, path.join(out, "LICENSE"));
    break;
  }
}
const vendor = path.join(out, "vendor");
await fs.mkdir(vendor, { recursive: true });
await fs.cp(path.join(here, "vendor"), vendor, { recursive: true });
console.log("Source bundle ready");
