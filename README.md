# Marketplace

Install and update mods on the goggles themselves, over Wi-Fi. More → tinkerglass → Mods →
Marketplace lists what the mod proxy serves for this firmware, what is installed, and which mods
have a newer version; OK on a row shows what it does to the goggles and then installs or updates
it. Nothing here needs a PC or the web app.

The proxy's API is the platform's: [docs/mod-proxy.md](https://github.com/tinkerglass-org/tinkerglass/blob/main/docs/mod-proxy.md).

It needs the Network mod joined to a network with **Internet over the join** on: the proxy is
HTTPS, and a joined link without that setting only reaches the goggles' own address. Without a
link the page still opens and lists the last catalog it read; the refresh says why it could not
reach the proxy.

## What it does with an install

The transaction is the one `tg mod apply` runs from a host, done on the goggles:

1. The release archive is downloaded from the proxy into `data/marketplace/downloads/`, and its
   SHA-256 is checked against the catalog's digest.
2. busybox's `unzip` unpacks it, and the unpacked tree is refused past
   `install.max_unpacked_bytes`; `release.json` is checked against the unpacked files (every
   file's size and digest) and its manifest, and the plan's id and version.
3. The next version's tree is built in the platform's upload stage: the installed tree plus the
   releases, a new `index`, `menu` and settings. The mod never writes `/vendor`; the running `tgd`
   commits the stage (verify, write, atomic swap), as it does for a host install.
4. The running session is asked to switch (`run/switch.req`), and the new version gets
   `install.settle_s` past `tgd`'s health check to report healthy. A version that does not become
   healthy is reverted to the one before it (`tgd revert`).

The job runs in a copy of the program under `data/marketplace/marketplace-job`: the switch stops
every program that runs from the install area, and the job has to outlive that to settle or revert
what it installed. Closing the popup does not stop it; the popup follows it through
`data/marketplace/job.state` while it is open, and the Home row shows the result after.

An install is refused while the mods run from a RAM try (`tg dev push`): restart the goggles and
install for good first.

## Trust

TLS is checked against the CA bundle the mod ships (`assets/ca.pem`, GTS Root R4; the goggles have
no CA store). The proxy's catalog is the trust boundary: the publisher is shown before an install,
and there is no on-device signature check — the same model as the web app and CLI without the
attestation check. The archive's digest comes from the catalog, so a proxy that lies is a proxy that
can install anything; point the mod at a proxy you trust.

## Files

| Path | |
|---|---|
| `data/marketplace/catalog.json` | the last listing read; the page opens from it without the network |
| `data/marketplace/job.state` | the job's phase, tone, value, detail and pid, written whole |
| `data/marketplace/plan.json` | the plan the job runs |
| `run/marketplace/marketplace.log` | the log the console's Logs screen reads |
| `data/marketplace/marketplace-job` | the job's copy of this program |
| `run/marketplace/status` | the Home row and console page (`mp_status`) |

Values (the CA path, timeouts, size limits, settle time) are in `contract.json`.

## Tests

`test/mp.test.ts` builds the mod's pure parts for the host (`test/mp_driver.c`): the JSON reader
and writer, SemVer ranges against node-semver, the listing read into variants and checked against a
fake device, the installed set, plans and their requirements, a release read from a ZIP, and the
next version's stage checked by `tgd`'s own index parser. The UI, the network and the job's `tgd`
calls run on the goggles only.

The test needs the platform checkout for the SDK headers and `tgd`'s index parser: it is
`$TG_PLATFORM`, else the platform this checkout sits in (`mods-external/<id>`), and it needs that
platform's `node_modules`. From a platform checkout:

```sh
./node_modules/.bin/tsx --test --test-force-exit --import=./host/leftovers.ts mods-external/marketplace/test/mp.test.ts
```

## Build

The platform builds and packs it, as it does any mod outside its tree:

```sh
./tg dev pack --dir=mods-external/marketplace   # out/tinkerglass-mod.zip
```
