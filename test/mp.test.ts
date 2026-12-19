// The marketplace's pure parts without the goggles: the JSON reader and writer, SemVer ranges as
// node-semver applies them, the proxy listing read into variants and checked against the device,
// the installed set, a plan and its requirements, one unpacked release and the next version's
// stage (the index checked by tgd's own loader). The driver is test/mp_driver.c.
//
// The platform checkout this mod is developed against is found from $TG_PLATFORM (the CI job checks
// it out beside the mod), else the platform this checkout sits in (mods-external/<id>).
import assert from "node:assert/strict";
import { execFileSync } from "node:child_process";
import { createHash } from "node:crypto";
import { mkdirSync, readFileSync, rmSync, writeFileSync } from "node:fs";
import { dirname, join, resolve } from "node:path";
import { fileURLToPath } from "node:url";
import { zipSync, strToU8 } from "fflate";

const HERE = dirname(fileURLToPath(import.meta.url));
/** The platform: its SDK headers, tgd's index parser and the host test helpers. */
const REPO = resolve(process.env.TG_PLATFORM || resolve(HERE, "../../.."));
const { hostC } = await import(join(REPO, "host/testing.ts"));
const { tmpDir } = await import(join(REPO, "host/leftovers.ts"));
const { validateManifest } = await import(join(REPO, "host/core/src/mod/manifest.ts"));

const { after, before, test } = hostC;

const TMP = tmpDir("marketplace-");
const BIN = join(TMP, "mp_driver");
const DRIVER_SRC = ["json", "semver", "util", "catalog", "installed", "plan", "release", "stage", "net", "job"].map((n) => join(HERE, `../src/${n}.c`));

before(() => {
  // mp_zip_extract runs busybox's unzip on the goggles; the host has unzip at the same arguments
  process.env.TG_ZIP_UNZIP = "/usr/bin/unzip";
  execFileSync("cc", [
    "-DTG_HOST", "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-O1",
    "-I", join(REPO, "device/sdk"), "-I", join(HERE, "../gen"), "-I", join(HERE, "../src"),
    "-I", join(REPO, "device/runtime/common"), "-I", join(REPO, "device/runtime/tgd"),
    "-o", BIN, join(HERE, "mp_driver.c"), ...DRIVER_SRC,
    join(REPO, "device/runtime/common/tgc.c"), join(REPO, "device/runtime/tgd/index.c"),
  ]);
});
after(() => rmSync(TMP, { recursive: true, force: true }));

/** Run commands (tab-separated fields); each answer is the lines before its "--". */
function run(...cmds: string[][]): string[][] {
  const input = cmds.map((c) => c.join("\t")).join("\n") + "\n";
  const out = execFileSync(BIN, { input }).toString();
  // an empty block is a command that printed nothing (root)
  return out.split("--\n").slice(0, -1).map((b) => b.split("\n").filter(Boolean)).filter((b) => b.length);
}
const one = (...c: string[]) => run(c)[0];
const sha = (data: Uint8Array | string) => createHash("sha256").update(data).digest("hex");

const MANIFEST = validateManifest(JSON.parse(readFileSync(resolve(HERE, "../mod.json"), "utf8")));

test("the manifest is a schema 3 mod with a menu entry, a Home row and its CA bundle", () => {
  assert.equal(MANIFEST.id, "marketplace");
  assert.equal(MANIFEST.schema, 3);
  assert.equal(MANIFEST.name, "Marketplace");
  assert.deepEqual(MANIFEST.requires, { network: ">=0.4.0 <1.0.0" });
  assert.deepEqual(MANIFEST.assets, ["assets/ca.pem"]);
  assert.equal(MANIFEST.build!.bins!.marketplace.use?.[0], "ui");
  assert.equal(MANIFEST.menu!.length, 1);
  assert.equal(MANIFEST.menu![0].run, "marketplace");
  assert.equal(MANIFEST.home!.status ?? "status", "status");
  assert.equal(MANIFEST.page!.status, true);
});

test("JSON: strings, numbers, escapes and nesting come back as written; a bad text is an error", () => {
  const text = '{"a":[1,2.5,-3,true,false,null],"b":"x\\"y\\n\\u00e9","c":{"d":[]}}';
  const [ok] = one("json", text);
  assert.match(ok, /^ok /);
  assert.deepEqual(JSON.parse(ok.slice(3)), JSON.parse(text), "the writer's text is the same value");
  assert.match(one("json", '{"a":')[0], /^err /);
  assert.match(one("json", "{a:1}")[0], /^err /);
  // an embedded NUL is kept, written back as the escape, and a key that contains one is not the
  // plain key with the same prefix
  const [nul] = one("json", '{"s":"a\\u0000b","a\\u0000x":1,"a":2}');
  assert.match(nul, /^ok /);
  assert.equal(JSON.parse(nul.slice(3)).s, "a\u0000b");
  assert.equal(JSON.parse(nul.slice(3)).a, 2, "a\\u0000x is not a");
  // many escaped strings do not outgrow the writer or the reader
  const many = "[" + Array.from({ length: 2000 }, () => '"\\n\\t\\u0000"').join(",") + "]";
  const [big] = one("json", many);
  assert.match(big, /^ok /);
  assert.deepEqual(JSON.parse(big.slice(3)), JSON.parse(many));
});

test("SHA-256 of the empty string and the abc vector", () => {
  assert.equal(one("sha", "")[0], sha(""));
  assert.equal(one("sha", "abc")[0], "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
});

test("versions and ranges: numeric order, pre-releases below their release, node-semver's pre-release rule", () => {
  const cmp = (a: string, b: string) => Number(one("cmp", a, b)[0]);
  assert.ok(cmp("1.2.3", "1.2.4") < 0);
  assert.equal(cmp("1.2.3", "1.2.3"), 0);
  assert.ok(cmp("1.10.0", "1.9.9") > 0);
  assert.ok(cmp("1.0.0-beta", "1.0.0") < 0);
  assert.ok(cmp("1.0.0-alpha", "1.0.0-beta") < 0);
  assert.ok(cmp("1.0.0-dev-aaa", "1.0.0-dev-bbb") < 0);
  const sat = (v: string, r: string) => one("sat", v, r)[0] === "1";
  assert.equal(sat("1.2.3", "^1.2.0"), true);
  assert.equal(sat("2.0.0", "^1.2.0"), false);
  assert.equal(sat("0.3.2", ">=0.3.0 <1.0.0"), true);
  assert.equal(sat("1.0.0", ">=0.3.0 <1.0.0"), false);
  assert.equal(sat("0.6.0", "^0.5.0 || ^0.6.0"), true);
  assert.equal(sat("1.0.1600", "1.0.1600"), true);
  assert.equal(sat("1.0.1600", "*"), true);
  assert.equal(sat("0.5.0-dev-eb2565f", "^0.5.0"), false, "a pre-release only matches a range naming one of its own version");
  assert.equal(sat("0.5.0-dev-eb2565f", "^0.5.0-dev-aaa"), true);
  // the partial and wildcard forms node-semver accepts in a range (the host validates with it)
  assert.equal(sat("1.5.0", "1.5.x"), true);
  assert.equal(sat("1.6.0", "1.5.x"), false);
  assert.equal(sat("0.4.0", "0.4.x"), true);
  assert.equal(sat("0.5.0", "0.4.x"), false);
  assert.equal(sat("1.5.3", "1.5"), true, "a partial version is a range");
  assert.equal(sat("1.6.0", "1.5"), false);
  assert.equal(sat("1.9.0", "1"), true);
  assert.equal(sat("2.0.0", "1"), false);
  assert.equal(sat("1.9.0", "<=1"), true);
  assert.equal(sat("2.0.0", "<=1"), false);
  assert.equal(sat("1.3.0", ">1.2"), true);
  assert.equal(sat("1.2.9", ">1.2"), false, ">1.2 starts at 1.3.0");
  assert.equal(sat("1.2.0", "^1.2"), true);
  assert.equal(sat("1.9.9", "^1.2"), true);
  assert.equal(sat("2.0.0", "^1.2"), false);
  assert.equal(sat("0.4.9", "~0.4"), true);
  assert.equal(sat("0.5.0", "~0.4"), false);
});

// ---- fixtures ---------------------------------------------------------------------------------

const ROOT = join(TMP, "root");
const CURRENT = join(ROOT, "vendor/tinkerglass/current");
const DATA = join(ROOT, "data/tinkerglass/data/marketplace");
const UPLOADS = join(ROOT, "data/tinkerglass/uploads");

const ENV = "1.0.1600";

/** An installed version: the index, menu and settings tgd's tree has, and each mod's release.json. */
function installedTree(mods: { id: string; version: string; kind?: string; sha?: string; src?: string; requires?: Record<string, string>; conflicts?: Record<string, string> }[]) {
  rmSync(CURRENT, { recursive: true, force: true });
  mkdirSync(join(CURRENT, "mods"), { recursive: true });
  const files: Record<string, { data: Uint8Array; mode: string; label: string }> = {};
  const add = (path: string, data: string | Uint8Array, mode: string, label: string) => {
    files[path] = { data: typeof data === "string" ? strToU8(data) : data, mode, label };
  };
  add("bin/tgd", "tgd", "0755", "exec");
  add("lib/loader.so", "loader", "0644", "lib");
  add("core/display.so", "display", "0644", "lib");
  add("core/menu.so", "menu", "0644", "lib");
  add("boot.rc", "start tgd\n", "0644", "file");
  for (const m of mods) {
    if ((m.kind ?? "mod") === "core") continue;
    add(`mods/${m.id}/${m.id}.so`, `preload ${m.version}`, "0644", "lib");
    add(`mods/${m.id}/bin/${m.id}`, `bin ${m.version}`, "0755", "exec");
    const meta = { schema: 1, source: m.src && m.src !== "local" ? m.src : `https://github.com/tinkerglass-org/tinkerglass-mod-${m.id}`,
      tag: `v${m.version}`, releaseId: 1, assetId: 2, sha256: m.sha ?? "0".repeat(64),
      mod: { schema: 1, sdk: "1.5.0", manifest: { schema: 3, sdk: "^1.5.0", id: m.id, name: m.id, version: m.version, summary: "x",
        platforms: { zv902: "1.0.1600" }, requires: m.requires, conflicts: m.conflicts,
        build: { preload: { src: ["x.c"] }, bins: { [m.id]: { src: ["x.c"] } } } } } };
    add(`mods/${m.id}/release.json`, JSON.stringify(meta) + "\n", "0644", "file");
  }
  const menu = [
    "core.display.0\t100\tDisplay\t\t\t\t\t",
    ...mods.filter((m) => (m.kind ?? "mod") !== "core").map((m) => `${m.id}.0\t200\t${m.id}\t\t\tmods/${m.id}/bin/${m.id}\t\tapp\t`),
    "core.settings.0\t300\tSettings",
  ].join("\n") + "\n";
  add("menu", menu, "0644", "file");
  const settings = [
    "tinkerglass-settings\t1",
    "mod\tcore.display\tDisplay",
    "enum\tcore.display\tstatus_icons\tall\tStatus icons\tall|active|off",
    ...mods.filter((m) => (m.kind ?? "mod") !== "core").flatMap((m) => [`mod\t${m.id}\t${m.id}`, `open\t${m.id}\t${m.id}.0\t${m.id}`]),
    "",
  ].join("\n");
  add("settings", settings, "0644", "file");
  const sorted = Object.keys(files).sort((a, b) => a.localeCompare(b));
  const id = sha(sorted.map((p) => `${p} ${sha(files[p].data)}\n`).join("")).slice(0, 8);
  const version = "0.5.0-dev-test";
  const lines = ["tinkerglass-index 1", `version ${version}`, `id ${id}`, "sdk 1.5.0",
    ...sorted.map((p) => `file ${p} ${files[p].mode} ${files[p].label} ${sha(files[p].data)} ${files[p].data.length}`),
    "preload lib/loader.so", "preload core/display.so", "preload core/menu.so",
    ...mods.map((m) => `mod ${m.id} ${m.version} ${m.kind ?? "mod"}`),
    ...mods.map((m) => `dir ${m.id.replace(/^core\./, "")}`), "boot_rc boot.rc", ""];
  for (const p of sorted) {
    mkdirSync(dirname(join(CURRENT, p)), { recursive: true });
    writeFileSync(join(CURRENT, p), files[p].data);
  }
  writeFileSync(join(CURRENT, "index"), lines.join("\n"), { mode: 0o644 });
  return { version, id, settings };
}

interface VariantSpec {
  id: string;
  version: string;
  repo: string;
  tag?: string;
  sdk?: string;
  firmware?: string;
  requires?: Record<string, string>;
  conflicts?: Record<string, string>;
  yanked?: boolean;
  size?: number;
  files?: { path: string; data: string; mode: string; label: string }[];
  panel?: boolean;
  summary?: string;
}

/** A catalog listing as the proxy serves one (the subset this mod reads). */
function listing(specs: VariantSpec[]): string {
  const repos = new Map<string, { url: string; releases: { tag: string; releaseId: number; mods: Record<string, unknown[]> }[] }>();
  for (const s of specs) {
    const url = `https://github.com/${s.repo}`;
    if (!repos.has(url)) repos.set(url, { url, releases: [] });
    const repo = repos.get(url)!;
    const tag = s.tag ?? `v${s.version}`;
    let rel = repo.releases.find((r) => r.tag === tag);
    if (!rel) repo.releases.push(rel = { tag, releaseId: 1000 + repo.releases.length, mods: {} });
    const manifest = { schema: 3, sdk: s.sdk ?? "^1.5.0", id: s.id, name: s.id[0].toUpperCase() + s.id.slice(1), version: s.version, summary: s.summary ?? "a test mod",
      platforms: { zv902: s.firmware ?? "1.0.1600" }, maturity: "beta", requires: s.requires, conflicts: s.conflicts,
      build: { preload: { src: ["x.c"] }, bins: { [s.id]: { src: ["x.c"] } } } };
    (rel.mods[s.id] ??= []).push({ assetId: 5000 + specs.indexOf(s), sha256: sha(`${s.id}@${s.version}`), size: s.size ?? 4096, manifest, ...(s.yanked ? { yanked: "malicious" } : {}) });
  }
  return JSON.stringify({ fetched: 1766000000, repos: [...repos.values()] });
}

function setCatalog(specs: VariantSpec[]) {
  mkdirSync(DATA, { recursive: true });
  writeFileSync(join(DATA, "catalog.json"), listing(specs));
}

/* The driver's tree and firmware come from the environment (util.c, -DTG_HOST): the same variables
 * the platform's own host builds use. */
const root = (firmware = ENV) => {
  process.env.TG_ROOT = ROOT;
  process.env.TG_FIRMWARE = firmware;
  return [];
};

test("the catalog: compatibility against the device, yanked and oversized variants dropped, the pick", () => {
  installedTree([{ id: "core.display", version: "1.1.0", kind: "core" }]);
  setCatalog([
    { id: "alpha", version: "0.2.0", repo: "tinkerglass-org/tinkerglass-mod-alpha" },
    { id: "alpha", version: "0.1.0", repo: "tinkerglass-org/tinkerglass-mod-alpha" },
    { id: "alpha", version: "0.3.0", repo: "someone/tinkerglass-mod-alpha" },
    { id: "old_sdk", version: "1.0.0", repo: "someone/x", sdk: "^2.0.0" },
    { id: "other_fw", version: "1.0.0", repo: "someone/y", firmware: "9.9.9" },
    { id: "gone", version: "1.0.0", repo: "someone/z", yanked: true },
    { id: "huge", version: "1.0.0", repo: "someone/h", size: 64 * 1024 * 1024 },
  ]);
  const [out] = run([...root(), "catalog"]);
  const v = out.filter((l) => l.startsWith("v\t")).map((l) => l.split("\t"));
  const by = (id: string) => v.filter((r) => r[1] === id);
  assert.equal(by("gone").length, 0, "a yanked variant is not offered");
  assert.equal(by("huge").length, 0, "an archive over the limit is not offered");
  assert.deepEqual(by("old_sdk").map((r) => [r[4], r[5]]), [["0", "needs SDK ^2.0.0"]]);
  assert.deepEqual(by("other_fw").map((r) => [r[4], r[5]]), [["0", "needs firmware 9.9.9"]]);
  assert.equal(by("alpha").every((r) => r[4] === "1"), true);
  assert.match(out.join("\n"), /^pick network -$/m, "no network in this catalog");
  // on a tie the organization's repository wins
  setCatalog([
    { id: "tie", version: "1.0.0", repo: "someone/tinkerglass-mod-tie" },
    { id: "tie", version: "1.0.0", repo: "tinkerglass-org/tinkerglass-mod-tie" },
  ]);
  const [t] = run([...root(), "catalog"]);
  const tie = t.filter((l) => l.startsWith("v\ttie\t"));
  assert.equal(tie.length, 2);
  // an unknown firmware cannot be checked: the variant is offered, as the host does with none
  setCatalog([{ id: "alpha", version: "0.2.0", repo: "tinkerglass-org/tinkerglass-mod-alpha", firmware: "9.9.9" }]);
  assert.deepEqual(run([...root(""), "catalog"])[0].filter((l) => l.startsWith("v\talpha\t")).map((l) => l.split("\t")[4]), ["1"]);
});

test("reading the installed set: index, mods, each mod's requirements and digest", () => {
  installedTree([
    { id: "core.display", version: "1.1.0", kind: "core" },
    { id: "alpha", version: "0.1.0", sha: "a".repeat(64), src: "https://github.com/tinkerglass-org/tinkerglass-mod-alpha", requires: { core: "^1.0.0" } },
    { id: "network", version: "0.4.0", sha: "b".repeat(64), src: "https://github.com/tinkerglass-org/tinkerglass-mod-network" },
  ]);
  const [out] = run([...root(), "installed"]);
  assert.match(out[0], /^version 0\.5\.0-dev-test id [0-9a-f]{8} sdk 1\.5\.0 rc boot\.rc ram 0$/);
  const mods = out.filter((l) => l.startsWith("mod\t")).map((l) => l.split("\t"));
  assert.deepEqual(mods.map((m) => [m[1], m[2], m[3]]), [["core.display", "1.1.0", "core"], ["alpha", "0.1.0", "mod"], ["network", "0.4.0", "mod"]]);
  const alpha = mods.find((m) => m[1] === "alpha")!;
  assert.equal(alpha[4], "aaaaaaaa");
  assert.equal(alpha[5], "https://github.com/tinkerglass-org/tinkerglass-mod-alpha");
  assert.equal(alpha[6], "core=^1.0.0");
  // no index: an error, not an empty set
  rmSync(join(CURRENT, "index"));
  assert.match(run([...root(), "installed"])[0][0], /^err the installed index is unreadable/);
});

test("a plan for one mod: the catalog's pick, pulled-in requirements, the whole set checked", () => {
  const src = (n: string) => `https://github.com/tinkerglass-org/tinkerglass-mod-${n}`;
  installedTree([
    { id: "core.display", version: "1.1.0", kind: "core" },
    { id: "alpha", version: "0.1.0", sha: "a".repeat(64), src: src("alpha") },
    { id: "network", version: "0.4.0", sha: "b".repeat(64), src: src("network"), requires: { "core.display": "^1.0.0" } },
  ]);
  setCatalog([
    { id: "alpha", version: "0.2.0", repo: "tinkerglass-org/tinkerglass-mod-alpha", requires: { gamma: "^1.0.0" } },
    { id: "alpha", version: "0.3.0", repo: "someone/tinkerglass-mod-alpha" },
    { id: "gamma", version: "1.0.0", repo: "tinkerglass-org/tinkerglass-mod-gamma" },
    { id: "beta", version: "1.0.0", repo: "tinkerglass-org/tinkerglass-mod-beta", requires: { alpha: "^0.2.0", delta: "^1.0.0" } },
    { id: "delta", version: "1.0.0", repo: "tinkerglass-org/tinkerglass-mod-delta", conflicts: { network: "^0.4.0" } },
    { id: "zeta", version: "1.0.0", repo: "tinkerglass-org/tinkerglass-mod-zeta", requires: { epsilon: "^2.0.0" } },
    { id: "epsilon", version: "1.0.0", repo: "tinkerglass-org/tinkerglass-mod-epsilon" },
    { id: "nosdk", version: "1.0.0", repo: "someone/nosdk", sdk: "^3.0.0" },
  ]);

  // an installed mod updates only from its own repository: alpha 0.2.0 (org), not 0.3.0 (someone)
  const [up] = run([...root(), "plan", "alpha"]);
  assert.equal(up[0], "n 2 bytes 8192");
  assert.match(up[1], /^t alpha 0\.2\.0 from=0\.1\.0 update=1 size=4096 sha=[0-9a-f]{8} tag=v0\.2\.0 src=https:\/\/github\.com\/tinkerglass-org\/tinkerglass-mod-alpha$/);
  assert.match(up[2], /^t gamma 1\.0\.0 from=- update=0 /, "its requirement is pulled in from the catalog");

  // not installed: beta, its requirements alpha (a requirement of the plan, not an installed mod:
  // the catalog's pick, the newest compatible) and delta; delta's conflicts with network refuse all
  assert.deepEqual(run([...root(), "plan", "beta"])[0], ["err beta needs alpha ^0.2.0; the goggles would have 0.1.0"]);

  // an installed mod asked for by id: no newer version in its repository
  assert.deepEqual(run([...root(), "plan", "network"])[0], ["err network 0.4.0 is installed; the catalog has nothing newer from its repository"]);
  // a requirement the catalog cannot satisfy
  assert.deepEqual(run([...root(), "plan", "zeta"])[0], ["err zeta needs epsilon (^2.0.0): the catalog has no version that fits"]);
  // incompatible
  assert.deepEqual(run([...root(), "plan", "nosdk"])[0], ["err the catalog does not have nosdk for this firmware"]);
  assert.deepEqual(run([...root(), "plan", "nothing"])[0], ["err the catalog does not have nothing for this firmware"]);

  // no updates: alpha's catalog is newer than installed, so ask for the updates plan
  setCatalog([{ id: "network", version: "0.4.0", repo: "tinkerglass-org/tinkerglass-mod-network" }]);
  assert.deepEqual(run([...root(), "plan", "-"])[0], ["err every mod is up to date"]);
  setCatalog([
    { id: "alpha", version: "0.2.0", repo: "tinkerglass-org/tinkerglass-mod-alpha" },
    { id: "network", version: "0.5.0", repo: "tinkerglass-org/tinkerglass-mod-network" },
    { id: "alpha", version: "0.9.0", repo: "someone/tinkerglass-mod-alpha" },
    { id: "network", version: "0.9.0", repo: "someone/tinkerglass-mod-network" },
  ]);
  const [all] = run([...root(), "plan", "-"]);
  assert.equal(all[0], "n 2 bytes 8192");
  assert.deepEqual(all.slice(1).map((l) => l.split(" ")[1] + " " + l.split(" ")[2]), ["alpha 0.2.0", "network 0.5.0"]);
});

test("the plan file round-trips", () => {
  installedTree([
    { id: "core.display", version: "1.1.0", kind: "core" },
    { id: "alpha", version: "0.1.0", sha: "a".repeat(64), src: "https://github.com/tinkerglass-org/tinkerglass-mod-alpha" },
    { id: "network", version: "0.4.0", sha: "b".repeat(64), src: "https://github.com/tinkerglass-org/tinkerglass-mod-network" },
  ]);
  setCatalog([
    { id: "alpha", version: "0.2.0", repo: "tinkerglass-org/tinkerglass-mod-alpha" },
    { id: "network", version: "0.5.0", repo: "tinkerglass-org/tinkerglass-mod-network" },
  ]);
  const path = join(TMP, "plan.txt");
  assert.deepEqual(one(...root(), "planfile", path), ["ok 2"]);
  assert.match(readFileSync(path, "utf8"), /^tinkerglass-marketplace-plan 1\ntarget alpha 0\.2\.0 v0\.2\.0 [0-9a-f]{64} 4096 \d+ \d+ 0\.1\.0 https:\/\/github\.com\/tinkerglass-org\/tinkerglass-mod-alpha\n/);
  // a target without a digest or a source is refused, and a plan with no targets is empty
  writeFileSync(path, "tinkerglass-marketplace-plan 1\ntarget alpha 0.2.0 v0.2.0 abc 4096 1 2 - https://x\n");
  assert.match(one(...root(), "planread", path)[0], /^err the plan has an incomplete line$/);
  writeFileSync(path, "tinkerglass-marketplace-plan 1\n");
  assert.match(one(...root(), "planread", path)[0], /^err the plan has nothing to install$/);
  writeFileSync(path, "not a plan\n");
  assert.match(one(...root(), "planread", path)[0], /^err the plan is not format 1$/);
});

// ---- releases and the stage -------------------------------------------------------------------

/** A release archive the way a host's `tg mod pack` writes one (host/core/src/mod/release.ts). */
function makeRelease(id: string, version: string, opts: { sdk?: string; panel?: boolean; tamper?: (files: Map<string, Uint8Array>, meta: any) => void; sdkMeta?: string; drop?: string[] } = {}) {
  const manifest = validateManifest({
    schema: 3, sdk: "^1.5.0", id, name: id[0].toUpperCase() + id.slice(1), version, summary: "a test mod", description: "A test mod for the marketplace's own tests.",
    platforms: { zv902: "1.0.1600" }, maturity: "beta", assets: ["assets/*"],
    build: { preload: { src: ["x.c"] }, bins: { [id]: { src: ["x.c"] } } },
    menu: [{ label: id[0].toUpperCase() + id.slice(1), subtitle: "test", run: id, priority: 210, kind: "toggle", state: `${id}/${id}.state` }],
    config: { on: { type: "bool", label: "On", default: true, live: true, help: "x" } },
    home: { order: 40, glyph: "picture", idle: "Off", hint: "test", card: true, footer: id, pills: ["picture"] },
    page: { status: true },
  });
  const files = new Map<string, Uint8Array>([
    [`mods/${id}/${id}.so`, strToU8(`preload ${id} ${version}`)],
    [`mods/${id}/bin/${id}`, strToU8(`bin ${id} ${version}`)],
    [`mods/${id}/assets/pic.rgba`, strToU8("rgba")],
    [`mods/${id}/assets/ca.pem`, strToU8("ca")],
  ]);
  const metaFiles = [...files].map(([path, data]) => ({ path, size: data.length, sha256: sha(data), mode: path.includes("/bin/") ? "0755" : "0644", label: path.endsWith(".so") ? "lib" : path.includes("/bin/") ? "exec" : "file" }));
  const panel = new Map<string, Uint8Array>([["index.html", strToU8("<html></html>")]]);
  const meta: any = { schema: 1, sdk: opts.sdkMeta ?? "1.5.0", manifest: { ...manifest, ...(opts.sdk ? { sdk: opts.sdk } : {}) }, files: metaFiles,
    ...(opts.panel ? { panel: { entry: "index.html", files: [...panel].map(([path, data]) => ({ path, size: data.length, sha256: sha(data) })) } } : {}) };
  opts.tamper?.(files, meta);
  const entries: Record<string, Uint8Array> = { "release.json": strToU8(JSON.stringify(meta)) };
  for (const [path, data] of files) if (!opts.drop?.includes(path)) entries[`files/${path}`] = data;
  for (const [path, data] of opts.panel ? panel : []) entries[`panel/${path}`] = data;
  return zipSync(entries);
}

/** Unpack an archive the way the job does: busybox's unzip through mp_zip_extract. */
const UNZIP = join(TMP, "unzip");
function unpack(name: string, zip: Uint8Array, viaDriver = true) {
  const zipPath = join(TMP, `${name}.zip`);
  writeFileSync(zipPath, zip);
  const [res] = viaDriver ? run(["extract", zipPath, join(TMP, name)]) : [[]];
  return { dir: join(TMP, name), res };
}

test("a release: release.json checked, every file checked against it, the archive's digests", () => {
  const ok = unpack("rel-ok", makeRelease("probe", "1.0.0"));
  const [out, errs] = [run(["release", ok.dir, "probe", "1.0.0"])[0], run(["release", ok.dir, "probe", "1.0.0"])];
  assert.equal(errs.length, 1);
  assert.match(out[0], /^ok probe 1\.0\.0 sdk 1\.5\.0 files 4 panel 0$/);
  assert.match(out[1], /^f mods\/probe\/probe\.so 0644 lib \d+ [0-9a-f]{8}$/);
  assert.match(out[2], /^f mods\/probe\/bin\/probe 0755 exec \d+ [0-9a-f]{8}$/);
  assert.match(out.find((l) => l.startsWith("meta "))!, /^meta \{"schema":1,"source":"","tag":"","releaseId":0,"assetId":0,"sha256":"","mod":\{"schema":1,"sdk":"1\.5\.0",/);
  // another mod or version is refused
  assert.deepEqual(run(["release", ok.dir, "other", ""])[0], ["err the archive holds another mod"]);
  assert.deepEqual(run(["release", ok.dir, "probe", "2.0.0"])[0], ["err the archive holds another version"]);

  // a file edited after release.json was written
  const bad = unpack("rel-bad", makeRelease("probe", "1.0.0", { tamper: (files) => files.set("mods/probe/bin/probe", strToU8("evil")) }));
  assert.deepEqual(run(["release", bad.dir, "probe", "1.0.0"])[0], ["err the digest of mods/probe/bin/probe does not match release.json"]);
  // a binary missing from the archive
  const missing = unpack("rel-missing", makeRelease("probe", "1.0.0", { drop: ["mods/probe/bin/probe"] }));
  assert.deepEqual(run(["release", missing.dir, "probe", "1.0.0"])[0], ["err the archive lacks mods/probe/bin/probe"]);
  // a file that is not where its mode and label belong
  const wrong = unpack("rel-wrong", makeRelease("probe", "1.0.0", { tamper: (_f, meta) => { meta.files[1].label = "file"; } }));
  assert.deepEqual(run(["release", wrong.dir, "probe", "1.0.0"])[0], ["err a release file is not where its mode and label belong"]);
  // a file the manifest does not name (not an asset, not a bin, not the preload)
  const extra = unpack("rel-extra", makeRelease("probe", "1.0.0", { tamper: (files, meta) => {
    files.set("mods/probe/bin/other", strToU8("x"));
    meta.files.push({ path: "mods/probe/bin/other", size: 1, sha256: sha("x"), mode: "0755", label: "exec" });
  } }));
  assert.deepEqual(run(["release", extra.dir, "probe", "1.0.0"])[0], ["err a release file is not where its mode and label belong"]);
  // the panel: declared by the manifest and absent, or present and not declared
  const noPanel = unpack("rel-nopanel", makeRelease("probe", "1.0.0", { tamper: (_f, meta) => { meta.manifest.web = { panel: "index.html" }; } }));
  assert.deepEqual(run(["release", noPanel.dir, "probe", "1.0.0"])[0], ["err the release's panel does not match its manifest"]);
  const panelOk = unpack("rel-panel", makeRelease("probe", "1.0.0", { tamper: (_f, meta) => { meta.manifest.web = { panel: "index.html" }; }, panel: true }));
  assert.match(run(["release", panelOk.dir, "probe", "1.0.0"])[0][0], /^ok probe 1\.0\.0 sdk 1\.5\.0 files 4 panel 1$/);
  // SDK: another major, or newer than the runtime
  const major = unpack("rel-major", makeRelease("probe", "1.0.0", { sdkMeta: "2.0.0" }));
  assert.deepEqual(run(["release", major.dir, "probe", "1.0.0"])[0], ["err the release was built for another SDK"]);
  const newer = unpack("rel-newer", makeRelease("probe", "1.0.0", { sdkMeta: "1.6.0" }));
  assert.deepEqual(run(["release", newer.dir, "probe", "1.0.0"])[0], ["err the release was built for another SDK"]);
});

test("the next version's tree: kept files, the new release's files, and the index tgd's loader accepts", () => {
  installedTree([
    { id: "core.display", version: "1.1.0", kind: "core" },
    { id: "core.menu", version: "1.1.0", kind: "core" },
    { id: "core.settings", version: "1.6.0", kind: "core" },
    { id: "alpha", version: "0.1.0", sha: "a".repeat(64), src: "https://github.com/tinkerglass-org/tinkerglass-mod-alpha" },
  ]);
  const { dir } = unpack("stage-rel", makeRelease("probe", "1.0.0"));
  const stage = join(UPLOADS, "s1");
  rmSync(stage, { recursive: true, force: true });
  const [out] = run(["stage", stage, "index", dir]);
  const dirName = out.find((l) => l.startsWith("dir "))!.slice(4);
  assert.match(dirName, /^v0\.5\.0-dev-test-[0-9a-f]{8}$/);

  // the index: every staged file listed, sorted by localeCompare, the id over the list, tgd's checks pass
  const index = readFileSync(join(stage, "index"), "utf8").trimEnd().split("\n");
  const rows = index.filter((l) => l.startsWith("file ")).map((l) => l.split(" "));
  const paths = rows.map((r) => r[1]);
  assert.deepEqual(paths, [...paths].sort((a, b) => a.localeCompare(b)));
  assert.ok(paths.includes("mods/alpha/alpha.so"), "the kept mod's files stay");
  assert.ok(paths.includes("mods/probe/bin/probe"));
  assert.ok(paths.includes("mods/probe/assets/pic.rgba"));
  assert.ok(paths.includes("mods/probe/release.json"));
  assert.ok(paths.includes("menu"), "menu is in the staged file tree");
  assert.ok(paths.includes("settings"), "settings is in the staged file tree");
  assert.equal(sha(rows.map((r) => `${r[1]} ${r[4]}\n`).join("")).slice(0, 8), dirName.slice(-8));
  for (const r of rows) {
    const data = readFileSync(join(stage, "files", r[1]));
    assert.equal(data.length, Number(r[5]));
    assert.equal(sha(data), r[4]);
    if (r[1].startsWith("mods/probe/")) assert.equal(Number.parseInt(r[2], 8) & 0o777, r[3] === "exec" ? 0o755 : 0o644);
  }
  assert.deepEqual(index.filter((l) => l.startsWith("mod ")), [
    "mod core.display 1.1.0 core", "mod core.menu 1.1.0 core", "mod core.settings 1.6.0 core",
    "mod alpha 0.1.0 mod", "mod probe 1.0.0 mod"]);
  assert.deepEqual(index.filter((l) => l.startsWith("preload ")), ["preload lib/loader.so", "preload core/display.so", "preload core/menu.so", "preload mods/alpha/alpha.so", "preload mods/probe/probe.so"]);
  assert.equal(index.at(-1), "boot_rc boot.rc");
  // rows.length now includes menu and settings in the staged file tree
  assert.deepEqual(one("idxcheck", join(stage, "index")), [`ok 0.5.0-dev-test ${dirName.slice(-8)} files ${rows.length} mods 5 preload 5`]);

  // the menu: kept lines and the new mod's from its manifest, in priority order
  const menu = readFileSync(join(stage, "menu"), "utf8").trimEnd().split("\n");
  assert.ok(menu.includes("alpha.0\t200\talpha\t\t\tmods/alpha/bin/alpha\t\tapp\t"));
  assert.equal(menu.find((l) => l.startsWith("probe.")), "probe.0\t210\tProbe\ttest\t\tmods/probe/bin/probe\t\ttoggle\tprobe/probe.state");
  assert.deepEqual(menu.map((l) => l.split("\t")[0]), ["core.display.0", "alpha.0", "probe.0", "core.settings.0"]);

  // the settings: the kept blocks verbatim (the core's wording is not on the device), the new mod's from its manifest
  const settings = readFileSync(join(stage, "settings"), "utf8");
  assert.match(settings, /^tinkerglass-settings\t1\n/);
  assert.match(settings, /\nmod\tcore\.display\tDisplay\nenum\tcore\.display\tstatus_icons\tall\tStatus icons\tall\|active\|off\n/);
  assert.match(settings, /\nmod\talpha\talpha\nopen\talpha\talpha\.0\talpha\n/);
  assert.match(settings, /\nmod\tprobe\tProbe\nhome\tprobe\t40\tpicture\tstatus\tProbe\tOff\ttest\ncard\tprobe\nfooter\tprobe\tprobe\npills\tprobe\tpicture\npage\tprobe\t\t\n/);
  assert.match(settings, /\nopen\tprobe\tprobe\.0\tProbe\n/);
  assert.match(settings, /\nbool\tprobe\ton\t1\tOn\nlive\tprobe\ton\n/);

  // the staged release.json carries the plan's identity around the archive's mod
  const rel = JSON.parse(readFileSync(join(stage, "files/mods/probe/release.json"), "utf8"));
  assert.equal(rel.schema, 1);
  assert.equal(rel.source, "https://github.com/tinkerglass-org/tinkerglass-mod-test");
  assert.equal(rel.tag, "v1.0.0");
  assert.equal(rel.releaseId, 11);
  assert.equal(rel.assetId, 22);
  assert.equal(rel.sha256, sha("0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"));
  assert.equal(rel.mod.manifest.id, "probe");
  assert.equal(rel.mod.manifest.version, "1.0.0");
});

test("a kept mod's menu lines stay and the new lines sort around them; the file limit is enforced", () => {
  installedTree([
    { id: "core.display", version: "1.1.0", kind: "core" },
    { id: "alpha", version: "0.1.0", sha: "a".repeat(64), src: "https://github.com/tinkerglass-org/tinkerglass-mod-alpha" },
  ]);
  const { dir } = unpack("stage-rel2", makeRelease("probe", "1.0.0"));
  const stage = join(UPLOADS, "s2");
  rmSync(stage, { recursive: true, force: true });
  const [out] = run(["stage", stage, "", dir]);
  assert.match(out[0], /^dir v0\.5\.0-dev-test-[0-9a-f]{8}$/);
  const menu = readFileSync(join(stage, "menu"), "utf8").trimEnd().split("\n");
  assert.equal(menu[1], "alpha.0\t200\talpha\t\t\tmods/alpha/bin/alpha\t\tapp\t");
  // the kept mod's settings block is the installed one, byte for byte
  assert.match(readFileSync(join(stage, "settings"), "utf8"), /\nmod\talpha\talpha\nopen\talpha\talpha\.0\talpha\n/);
});

test("an updated mod keeps its preload and its dir: the release replaces the files, not its place in the index", () => {
  installedTree([
    { id: "core.display", version: "1.1.0", kind: "core" },
    { id: "alpha", version: "0.1.0", sha: "a".repeat(64), src: "https://github.com/tinkerglass-org/tinkerglass-mod-alpha" },
  ]);
  const { dir } = unpack("stage-upd", makeRelease("alpha", "0.2.0"));
  const stage = join(UPLOADS, "s3");
  rmSync(stage, { recursive: true, force: true });
  run(["stage", stage, "", dir]);
  const index = readFileSync(join(stage, "index"), "utf8").trimEnd().split("\n");
  assert.ok(index.includes("preload mods/alpha/alpha.so"), "an updated mod is still preloaded (it would not load otherwise)");
  assert.ok(index.includes("dir alpha"), "tgd makes the updated mod's run and data dirs from the index");
  assert.ok(index.includes("mod alpha 0.2.0 mod"));
  assert.deepEqual(index.filter((l) => l.startsWith("dir ")), ["dir display", "dir alpha"]);
  // and a release that drops the preload (no library, the manifest without build.preload) is not preloaded
  const plain = unpack("stage-upd2", makeRelease("alpha", "0.3.0", { tamper: (files, meta) => {
    delete meta.manifest.build.preload;
    files.delete("mods/alpha/alpha.so");
    meta.files = meta.files.filter((f: { path: string }) => !f.path.endsWith(".so"));
  } }));
  const stage2 = join(UPLOADS, "s4");
  rmSync(stage2, { recursive: true, force: true });
  run(["stage", stage2, "", plain.dir]);
  const index2 = readFileSync(join(stage2, "index"), "utf8").trimEnd().split("\n");
  assert.ok(!index2.includes("preload mods/alpha/alpha.so"));
});

test("an archive that unpacks past the contract's limit is refused, and its files go", () => {
  // busybox unzip writes whatever the archive declares: the size is checked after it runs
  const big = new Uint8Array(64 * 1024 * 1024 + 1);
  const zip = zipSync({ "huge.bin": big });
  const { dir, res } = unpack("too-big", zip);
  assert.match(res![0], /^err the archive unpacks past 64 MB$/);
  assert.throws(() => readFileSync(join(dir, "huge.bin")), /ENOENT/, "the refused unpack leaves nothing behind");
});
