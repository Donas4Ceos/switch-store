<div align="center">
  <img src="docs/icon.png" width="140" alt="Switch Store icon">

  # Switch Store

  **A Switch game storefront for jailbroken PS5s.** Browse a catalogue with covers, pick a game, and let the console download it and drop it straight into EglantinePS5 — no PC in the loop.

  [![Version](https://img.shields.io/badge/version-2.4.9-e60012?style=flat-square)](../../releases/latest)
  [![PS5](https://img.shields.io/badge/PS5-PPSA99420-003791?style=flat-square)](#install-on-ps5)
  [![Node](https://img.shields.io/badge/node-%E2%89%A522-3c873a?style=flat-square)](https://nodejs.org)
  [![License](https://img.shields.io/badge/license-GPL--3.0-blue?style=flat-square)](LICENSE)
  [![Ko-fi](https://img.shields.io/badge/Ko--fi-support-FF5E5B?style=flat-square&logo=kofi&logoColor=white)](https://ko-fi.com/action_man)
</div>

![Switch Store web storefront](docs/screenshot-web.png)


> **Forked version.** This is a fork of Switch Store (v2.4.9) by Odob. Changes: console-side browser link capture (Padrino/Orbit style, works with the PS5 alone, no PC server needed), JSON/percent-encoded URL capture for DataNodes, and archives without a ROM (e.g. emulator "updates") are extracted to `/data/eglantineps5/bundles/` instead of failing.

---

## What is this?

Switch Store started as a LAN storefront that fed a **RomM** feed to
**EglantinePS5** (the experimental Switch 2 emulator port for PS5). It has grown
into two things that share one catalogue:

| | What it is | Where it runs |
| --- | --- | --- |
| **Native PS5 app** | The main event. A real PS5 title (`PPSA99420`) with its own SDL UI and a bundled console-side service (`switchd.elf`). Fully self-contained: it crawls the catalogue, verifies every game, resolves download links and unpacks ROMs on the console itself. | The PS5 — nothing on a PC |
| **PC storefront + RomM server** | The original zero-dependency Node server: a browser storefront with search, covers, a download queue and a library, plus a RomM-compatible API so EglantinePS5 can pull mirrored games. | Your PC on the LAN |

```
 ┌────────────────────── PS5 (PPSA99420) ──────────────────────┐
 │  Switch Store SDL UI          switchd.elf (service payload) │
 │  categories · cover grid  ──►  catalogue crawl (romslab)    │
 │  detail · downloads            link verification / resolve  │
 │  library · progress            HTTPS download · unpack      │
 └───────────────────────┬─────────────────────────────────────┘
                         ▼
        /data/eglantineps5/roms      games
        /data/eglantineps5/updates   updates & DLC
```

Nothing is bundled and nothing is uploaded anywhere. The store only fetches the
pages and files you ask it to, on your own network.

---

## Native PS5 app (`native/`)

> **v2.4.0 — fully console-only.** No PC helper, no PC server, no browser dialog
> and no firmware-specific kernel work.

- **Self-contained.** `switchd.elf` ships with libcurl + OpenSSL + libarchive +
  SQLite. The SDL app starts it automatically by streaming the ELF to the
  console's payload loader (`elfldr`, port `9021`) whenever the service isn't
  answering on `127.0.0.1:34279`.
- **Catalogue on console.** Crawls romslab's WordPress REST index (100 posts a
  page, ~9,600 games), caches it to `/data/switchstore/catalog.tsv`, and only
  refreshes new posts on later launches.
- **Verified before it's shown.** The service checks every indexed game once on
  the console and only lists games with a link it can resolve itself over plain
  HTTP — **FileKeeper** (countdown flow) and **Pixeldrain** (public API). Games
  that only exist on DataNodes / 1Fichier / ouo.io / Cloudflare-gated hosts are
  excluded from the catalogue.
- **Unpacked on the console.** Archives (ZIP / RAR / RAR5 / 7z) are unpacked
  with libarchive; only the `.nsp` / `.xci` / `.nsz` / `.nup` files are kept and
  the archive is deleted straight away. A direct `.nsp` download is moved as-is.
  - games → `/data/eglantineps5/roms`
  - updates & DLC → `/data/eglantineps5/updates`
- **An actual storefront, not a list.** Orbit-style dark UI: sidebar categories
  with counts, 6×2 cover grid with selection glow and format badge, detail view,
  Downloads tab (progress %, speed, state) and a Library tab. Covers are fetched
  through the service and cached on disk. Every category sorts **A → Z** by
  default; Triangle cycles A→Z / Z→A / NEWEST.
- **No minimum firmware check.** Metadata requests no minimum system software;
  the clean-room `libc.prx` runtime is verified on firmware 6.02, 12.70 and 13.60.
  Works on any jailbroken PS5 where homebrew titles can launch from
  `/data/homebrew`.

### Install on PS5

1. Grab the latest release zip from the
   [Releases page](../../releases/latest) (or build it — see below).
2. Copy the `PPSA99420/` folder to `/data/homebrew/` on the console (FTP `2121`
   in the usual jailbreak stack, or USB).
3. A folder loader such as **ShadowMountPlus** registers it on the home screen
   within a few seconds.
4. Launch **Switch Store**. `elfldr` (usually part of nexHEN / etaHEN) is used to
   start `switchd.elf` automatically. No `elfldr`? Add
   `/data/homebrew/PPSA99420/switchd.elf` to your loader's autoload list — the
   app finds the service on `127.0.0.1:34279` either way.
5. First launch: wait for the crawl + verification pass to finish, pick a game,
   press **Cross**. When it says *In Eglantine*, open EglantinePS5's Library.

### Controls (DualSense)

| Input | Catalogue | Game detail | Active job |
| --- | --- | --- | --- |
| D-pad / left stick | move | move between download options | – |
| L2 / R2 | jump a row | – | – |
| Cross | open game | start download of the selected option | – |
| Circle | – | back (cancels a running job first) | cancel |
| L1 / R1 | previous / next category | – | – |
| Triangle | cycle sort (A→Z · Z→A · NEWEST) | – | – |
| Options | Library (Eglantine files) | Library | Library |
| Square | Downloads window | Downloads window | Downloads window |

### Build from source

Built in WSL (Kali or any distro with the toolchain) using the
`pacbrew` PS5 payload SDK (`/opt/ps5-payload-sdk`, with the homebrew SDL2 /
SDL2_ttf / SDL2_image archives in its `target/user/homebrew`), LLVM 21,
`clang++`, `zlib` and `python3`:

```bash
# service payload (switchd.elf)
bash native/build-service.sh

# SDL title (eboot.bin -> native/package/PPSA99420/)
bash native/build.sh
```

Then upload `native/package/PPSA99420/` to `/data/homebrew/PPSA99420` on the
console (FTP), e.g. with `native/tools/deploy.ps1`:

```powershell
powershell -File native\tools\deploy.ps1 -Host_ <console-ip>
```

Close Switch Store first — `eboot.bin` cannot be overwritten while the app is
running. Full details, layout and gotchas: [`native/README.md`](native/README.md).

---

## PC storefront + RomM server

The repo root is the original zero-dependency Node server. It gives you a web
storefront on your LAN and speaks the RomM API that EglantinePS5's Library
understands. Node 22+; 7-Zip or Windows' bundled `tar` for archive extraction.

```
SwitchStore.bat          # or: node server.mjs
```

Console prints the LAN address and token. The storefront opens at
`http://localhost:8799`. First thing: **Refresh catalogue** in the bar (walks
romslab's REST index, ~100 s; interruptible and resumable).

To point EglantinePS5 at it: **Settings → Downloads → add source → RomM**, use
the LAN URL from the store window (e.g. `http://10.0.0.5:8799`) and the token
from **Settings → RomM token**, username/password empty. The feed only lists
games that are actually mirrored in `data/library/`.

**Get game** reads the post's download links and queues the base game, its
update and DLC as separate files, with mirrors as automatic fallbacks. Files
land in `data/downloads/`, are unpacked (RAR/ZIP/7z) and the ROM is moved to
`data/library/<id>/`. If a host hides the direct link, paste it into *Host
didn't give a direct link?* on the game page.

<details>
<summary><b>Data layout &amp; API</b></summary>

```
data/catalog.json        the indexed catalogue
data/library.json        what is mirrored, and the file ids the console asks for
data/library/<id>/       the ROM files the console pulls
data/downloads/<id>/     work area, cleaned after unpacking
data/cache/              covers served to the console
data/queue.json          the queue, so a restart does not forget it
data/settings.json       port, token, options
```

**Storefront** (LAN only, optional password in Settings):

```
POST   /api/datanodes/resolve       {url}
GET    /api/store/status
GET    /api/store/catalog?q=&format=&sort=&offset=&limit=
GET    /api/store/game/<id>?links=1
POST   /api/store/install           {id, links?: [{url, kind?}]}
POST   /api/store/refresh[?pages=N]
GET    /api/store/queue
POST   /api/store/queue/<id>/{retry,cancel,remove}
GET    /api/store/library
DELETE /api/store/library/<romId>
POST   /api/store/settings
```

**RomM** (Bearer token required — this is what the PS5 speaks):

```
GET /api/platforms
GET /api/roms?platform_ids=&with_files=true&limit=&offset=&order_by=&order_dir=
GET /api/roms/<file id>/files/content/<name>     200, or 206 with Range, 416 past end
GET /assets/romm/resources/covers/<file>
```

</details>

---

## What is verified, and what is not

Verified on a real PS5 (firmware 13.60):

- v2.4.0 app boots, service reports 2.4.0, catalogue migration/purge runs
- synthetic game zip → `/data/eglantineps5/roms/*.nsp`; update zip →
  `/data/eglantineps5/updates/*.nsp`; direct `.nsp` → `roms/`; downloads folder
  is empty after unpacking

Verified on the PC side:

- catalogue crawler: 9,597 Switch games indexed from 10,109 posts in ~100 s
- RomM contract read from EglantinePS5's own source (`headless/remote/romm/`):
  `/api/platforms`, `/api/roms`, ranged content requests with `206`/`416`,
  Bearer and Basic auth
- whole PC pipeline on a fixture: queue → download → unpack → library → feed →
  ranged content request
- storefront in a real browser

Not verified: a live download of a real game from romslab's FileKeeper mirror
end-to-end on the console (the link-resolve and unpack steps were each exercised
separately).

## Things that will bite

- **Keys and firmware are not here.** EglantinePS5 needs `prod.keys` and firmware
  dumped from your own console. Encrypted `.nsp`/`.xci` will not boot without
  them; unencrypted `.nup` and extracted game folders will.
- **Disk fills fast.** A Switch title is 2–20 GB. Remove games from the Library
  once the console has pulled them.
- **The first mirror tried may be wrong.** That is what fallbacks are for; if
  every mirror fails the job reports what each one said.
- **RomM compatibility is exact, the server is not RomM.** If Eglantine ever adds
  a call this store does not answer, the console gets an honest 404 rather than
  a silent failure.
- **Cover URLs point at romslab.** They are cached locally when a game is
  mirrored so the console never needs the internet for them.
- **1Fichier / nswvault were removed in v2.4.0.** Their free downloads enforce a
  per-IP cooldown that cannot be resolved on the console.
- **Never launch a second download while another job is active** — the service
  cancels the previous job and serialises jobs.
- **Legacy PC link resolver:** `lib/datanodes-resolver.mjs` drives a hidden Edge
  over CDP (`POST /api/datanodes/resolve`); it is not needed by the native app.

## Credits & license

- **ps5-homebrew-ui / ps5-native-app-boilerplate** (Ken / BlackBearReloaded,
  GPL-3.0-or-later) — the
  PS5 title linker script, CRT and `ps5-native-tool` used to build `PPSA99420`,
  and the clean-room `libc.prx` runtime. See
  `native/tools/ps5app/LICENSE-ps5-homebrew-ui.txt`.
- **cJSON** (MIT), **SQLite** (public domain), **Inter** fonts (SIL OFL 1.1,
  `native/assets/fonts/Inter-LICENSE.txt`), Mozilla CA bundle (MPL 2.0).
- Everything else in this repo is released under **GPL-3.0-or-later** — see
  [`LICENSE`](LICENSE).

## Support

Switch Store is free and open source. If it's useful to you and you'd like to say
thanks: **[ko-fi.com/action_man](https://ko-fi.com/action_man)** ☕

Not affiliated with Nintendo, romslab.com, or the EglantinePS5 authors. Built for
jailbroken consoles and homebrew; bring your own games, keys and firmware.
