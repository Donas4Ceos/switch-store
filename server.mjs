// switch-store: a LAN store for Switch games that hands them to EglantinePS5.
//
// Two faces on one port:
//   /            the storefront (browser, phone, anything on the LAN)
//   /api/*       the RomM contract the PS5's emulator speaks
//
// No dependencies. Node 22+ (uses built-in fetch, node:sqlite is not needed).
// Written for the same box VeraDesk runs on: it reads nothing it did not create,
// and the only outbound traffic is romslab and the file hosts you ask it to fetch.

import { createServer } from "node:http";
import { promises as fs } from "node:fs";
import { join, extname, basename } from "node:path";
import { loadSettings, saveSettings, paths as makePaths, lanAddresses } from "./lib/config.mjs";
import { Store, query } from "./lib/store.mjs";
import { crawlCatalog, fetchPost } from "./lib/romslab.mjs";
import { Library } from "./lib/library.mjs";
import { MirrorQueue } from "./lib/mirror.mjs";
import { handleRomm } from "./lib/romm.mjs";
import { capabilities } from "./lib/extract.mjs";
import { classifyLink, hostOf, resolveDirect } from "./lib/hosts.mjs";
import { request } from "./lib/util.mjs";
import { DatanodesResolver } from "./lib/datanodes-resolver.mjs";

const ROOT = import.meta.dirname;
const WEB = join(ROOT, "web");

const settings = await loadSettings(ROOT);
const paths = makePaths(ROOT);

const catalog = new Store(paths.catalog);
await catalog.load();

const library = new Library(paths.libraryIndex);
await library.load();

const queue = new MirrorQueue({ settings, paths, catalog, library });
await queue.load();

const crawl = { running: false, page: 0, pages: 0, indexed: 0, startedAt: null, error: null };

// Datanodes link resolver for the PS5 service: drives a hidden Edge/Chromium
// over CDP to pass datanodes' Turnstile check and click Free download with no
// user input, returning the signed tunnel URL. No file is downloaded on the PC.
const dnResolver = new DatanodesResolver({
  port: Number(process.env.SS_RESOLVER_PORT || 9334),
  profileDir: join(paths.data, "edge-profile"),
});

const MIME = {
  ".html": "text/html; charset=utf-8",
  ".js": "text/javascript; charset=utf-8",
  ".css": "text/css; charset=utf-8",
  ".json": "application/json",
  ".jpg": "image/jpeg",
  ".png": "image/png",
  ".svg": "image/svg+xml",
  ".ico": "image/x-icon",
};

function send(res, status, value) {
  const body = Buffer.from(JSON.stringify(value));
  res.writeHead(status, { "Content-Type": "application/json", "Content-Length": body.length });
  res.end(body);
}

async function readBody(req, limit = 1024 * 1024) {
  const chunks = [];
  let size = 0;
  for await (const chunk of req) {
    size += chunk.length;
    if (size > limit) throw new Error("body too large");
    chunks.push(chunk);
  }
  if (!chunks.length) return {};
  try {
    return JSON.parse(Buffer.concat(chunks).toString("utf8"));
  } catch {
    throw new Error("body is not JSON");
  }
}

// Optional password for the storefront only. The PS5 keeps using the RomM token.
function storeAllowed(req) {
  if (!settings.storePassword) return true;
  const header = req.headers["x-store-pass"] || "";
  const cookie = req.headers.cookie || "";
  return header === settings.storePassword || cookie.split(";").some((c) => c.trim() === `ss_pass=${settings.storePassword}`);
}

const server = createServer(async (req, res) => {
  const url = new URL(req.url, `http://${req.headers.host || "localhost"}`);
  const { pathname } = url;

  try {
    // ----- datanodes link resolver (called by the PS5 switchd service) -----
    if (pathname === "/api/datanodes/resolve") {
      if (req.method !== "GET" && req.method !== "POST") return send(res, 405, { error: "GET or POST" });
      let shareUrl = url.searchParams.get("url") || "";
      if (req.method === "POST") {
        const b = await readBody(req);
        if (b && typeof b.url === "string") shareUrl = b.url.trim();
      }
      if (!/^https?:\/\/([a-z0-9-]+\.)?datanodes\.to\//i.test(shareUrl)) return send(res, 400, { ok: false, error: "not a datanodes.to link" });
      try {
        const resolved = await dnResolver.resolve(shareUrl, { timeoutMs: 90000 });
        console.log(`[resolver] ${shareUrl} -> ${resolved.slice(0, 90)}…`);
        return send(res, 200, { ok: true, url: resolved });
      } catch (err) {
        console.log(`[resolver] failed ${shareUrl}: ${err.message}`);
        return send(res, 502, { ok: false, error: err.message || "resolver failed" });
      }
    }

    // ----- generic link resolver for the PS5 service (any locker) -----
    // DataNodes needs the headless browser (Turnstile); the other lockers are
    // handled by the plain page patterns in lib/hosts.mjs. The console posts
    // {"url": ...} and gets {"ok":true,"url":...} back to download directly.
    if (pathname === "/api/resolve") {
      if (req.method !== "POST") return send(res, 405, { ok: false, error: "POST only" });
      const b = await readBody(req);
      const shareUrl = typeof b.url === "string" ? b.url.trim() : "";
      if (!/^https?:\/\//i.test(shareUrl)) return send(res, 400, { ok: false, error: "bad url" });
      const host = hostOf(shareUrl);
      try {
        let resolved;
        if (host === "datanodes") {
          resolved = await dnResolver.resolve(shareUrl, { timeoutMs: 90000 });
        } else {
          const r = await resolveDirect(shareUrl);
          if (r.error) throw new Error(r.error);
          resolved = r.url;
        }
        console.log(`[resolve] ${host || "direct"} ${shareUrl} -> ${resolved.slice(0, 90)}…`);
        return send(res, 200, { ok: true, url: resolved });
      } catch (err) {
        console.log(`[resolve] failed ${shareUrl}: ${err.message}`);
        return send(res, 502, { ok: false, error: err.message || "resolve failed" });
      }
    }

    // ----- storefront API (before RomM, or its 404 would swallow these) -----
    if (pathname.startsWith("/api/store/")) {
      if (!storeAllowed(req)) return send(res, 401, { error: "password required" });
      return await storeApi(req, res, url);
    }

    // ----- RomM (the console) -----
    if (pathname.startsWith("/api/") || pathname.startsWith("/assets/")) {
      if (await handleRomm(req, res, { settings, library, paths, url })) return;
    }

    // ----- static storefront -----
    if (req.method === "GET" || req.method === "HEAD") {
      const rel = pathname === "/" ? "index.html" : pathname.replace(/^\/+/, "");
      const file = join(WEB, basename(rel));
      if (!file.startsWith(WEB)) return send404(res);
      try {
        const stat = await fs.stat(file);
        if (!stat.isFile()) throw new Error("not a file");
        res.writeHead(200, {
          "Content-Type": MIME[extname(file).toLowerCase()] || "application/octet-stream",
          "Content-Length": stat.size,
          "Cache-Control": "no-cache",
        });
        if (req.method === "HEAD") return res.end();
        res.end(await fs.readFile(file));
        return;
      } catch {
        return send404(res);
      }
    }

    send404(res);
  } catch (err) {
    console.error("[switch-store]", err);
    if (!res.headersSent) send(res, 500, { error: err.message || "server error" });
    else res.end();
  }
});

function send404(res) {
  res.writeHead(404, { "Content-Type": "text/plain; charset=utf-8" });
  res.end("not found");
}

async function storeApi(req, res, url) {
  const { pathname, searchParams } = url;

  if (req.method === "GET" && pathname === "/api/store/status") {
    const caps = await capabilities();
    return send(res, 200, {
      catalog: {
        count: catalog.size(),
        lastBuilt: await catalog.lastBuilt(),
        crawl,
      },
      library: {
        games: library.roms.length,
        files: library.roms.reduce((n, rom) => n + rom.files.length, 0),
        bytes: library.roms.reduce(
          (n, rom) => n + rom.files.reduce((m, file) => m + (file.size || 0), 0),
          0,
        ),
      },
      queue: {
        active: queue.active,
        jobs: queue.snapshot().slice(0, 8),
      },
      capabilities: caps,
      lan: lanAddresses(settings),
      platform: { id: settings.platformId, slug: "switch" },
      settings: {
        port: settings.port,
        token: settings.token,
        feedOnlyReady: settings.feedOnlyReady,
        deleteArchives: settings.deleteArchives,
        storePassword: Boolean(settings.storePassword),
        romslab: settings.romslab,
      },
    });
  }

  if (req.method === "GET" && pathname === "/api/store/catalog") {
    const result = query(catalog.all(), {
      q: searchParams.get("q") || "",
      format: searchParams.get("format") || "",
      letter: searchParams.get("letter") || "",
      sort: searchParams.get("sort") || "new",
      offset: Math.max(Number(searchParams.get("offset") || 0), 0),
      limit: Math.min(Math.max(Number(searchParams.get("limit") || 60), 1), 200),
    });
    // Whether a game is already on disk, so the UI can say "In library".
    const ready = new Set(library.roms.map((rom) => rom.slug));
    return send(res, 200, {
      ...result,
      items: result.items.map((item) => ({ ...item, ready: ready.has(item.slug) })),
    });
  }

  // Cover proxy for the native PS5 app: romslab covers are hotlinked from the
  // internet, the console only talks plain HTTP to this PC. Cached on disk.
  if (req.method === "GET" && pathname.startsWith("/api/store/cover/")) {
    const id = decodeURIComponent(pathname.slice("/api/store/cover/".length));
    const entry = catalog.get(id) || catalog.all().find((item) => item.slug === id);
    if (!entry || !entry.cover) return send(res, 404, { error: "no cover" });
    let ext = ".jpg";
    try {
      const m = new URL(entry.cover).pathname.match(/\.(jpe?g|png|webp)$/i);
      if (m) ext = `.${m[1].toLowerCase()}`;
    } catch {
      // keep .jpg
    }
    const name = `cat-${entry.wpId || entry.id}${ext}`;
    const file = join(paths.cache, name);
    let data = null;
    try {
      data = await fs.readFile(file);
    } catch {
      // not cached yet
    }
    if (!data) {
      try {
        const r = await request(entry.cover, { headers: { Referer: "https://romslab.com/" } });
        if (!r.ok) return send(res, 502, { error: `cover HTTP ${r.status}` });
        data = Buffer.from(await r.arrayBuffer());
        await fs.mkdir(paths.cache, { recursive: true });
        await fs.writeFile(file, data).catch(() => {});
      } catch (err) {
        return send(res, 502, { error: `cover failed: ${err.message}` });
      }
    }
    const type = ext === ".png" ? "image/png" : ext === ".webp" ? "image/webp" : "image/jpeg";
    res.writeHead(200, {
      "Content-Type": type,
      "Content-Length": data.length,
      "Cache-Control": "max-age=3600",
    });
    res.end(data);
    return true;
  }

  const gameMatch = pathname.match(/^\/api\/store\/game\/([^/]+)$/);
  if (req.method === "GET" && gameMatch) {
    const id = decodeURIComponent(gameMatch[1]);
    const entry =
      catalog.get(id) || catalog.all().find((item) => item.slug === id) || null;
    if (!entry) return send(res, 404, { error: "no such game" });

    let links = entry.links;
    if (!links || searchParams.get("links") === "1") {
      try {
        if (!links) {
          const parsed = await fetchPost(settings.romslab, entry.url);
          entry.links = parsed.links;
          entry.version = parsed.version || entry.version;
          catalog.upsert(entry);
          await catalog.flush();
          links = entry.links;
        }
      } catch (err) {
        return send(res, 200, { ...entry, links: [], linkError: err.message });
      }
    }
    const rom = library.bySlug(entry.slug);
    return send(res, 200, { ...entry, links, library: rom || null });
  }

  if (req.method === "POST" && pathname === "/api/store/install") {
    const body = await readBody(req);
    const entry = catalog.get(body.id) || catalog.all().find((item) => item.slug === body.id);
    if (!entry) return send(res, 404, { error: "no such game" });

    // Manual links (from the paste box) become the source list. They are the
    // fallback for lockers that hide the real URL behind their own page.
    let links = null;
    if (Array.isArray(body.links) && body.links.length) {
      links = body.links
        .map((raw) => {
          const url = typeof raw === "string" ? raw : raw?.url;
          if (!/^https?:\/\//i.test(url || "")) return null;
          const classified = classifyLink(url, raw?.label || "") || {
            host: "direct",
            kind: "game",
            mirror: false,
          };
          const kind = ["game", "update", "dlc"].includes(raw?.kind) ? raw.kind : classified.kind;
          return { url, label: raw?.label || "Manual link", host: classified.host, kind, mirror: false };
        })
        .filter(Boolean);
      if (!links.length) return send(res, 400, { error: "no usable links in that list" });
    }

    const job = await queue.enqueue(entry, { links });
    return send(res, 200, { job });
  }

  if (req.method === "POST" && pathname === "/api/store/refresh") {
    if (crawl.running) return send(res, 409, { error: "already crawling", crawl });
    const maxPages = Math.max(Number(searchParams.get("pages") || 0), 0) || Infinity;
    crawl.running = true;
    crawl.page = 0;
    crawl.pages = 0;
    crawl.indexed = catalog.size();
    crawl.startedAt = new Date().toISOString();
    crawl.error = null;
    crawlCatalog({
      base: settings.romslab,
      store: catalog,
      maxPages,
      onProgress: (p) => {
        crawl.page = p.page;
        crawl.pages = p.pages;
        crawl.indexed = p.indexed;
      },
    })
      .catch((err) => {
        crawl.error = err.message;
      })
      .finally(() => {
        crawl.running = false;
      });
    return send(res, 202, { started: true });
  }

  if (req.method === "GET" && pathname === "/api/store/queue") {
    return send(res, 200, { active: queue.active, jobs: queue.snapshot() });
  }

  const jobMatch = pathname.match(/^\/api\/store\/queue\/([^/]+)(?:\/(retry|cancel|remove))?$/);
  if (jobMatch) {
    const [, jobId, action] = jobMatch;
    if (req.method === "POST" && action === "retry") {
      await queue.retry(jobId);
      return send(res, 200, { ok: true });
    }
    if (req.method === "POST" && action === "cancel") {
      return send(res, 200, { ok: queue.cancel(jobId) });
    }
    if (req.method === "POST" && action === "remove") {
      return send(res, 200, { ok: await queue.remove(jobId) });
    }
    const job = queue.get(jobId);
    return job ? send(res, 200, { job }) : send(res, 404, { error: "no such job" });
  }

  if (req.method === "GET" && pathname === "/api/store/library") {
    return send(res, 200, {
      games: library.roms.map((rom) => ({
        romId: rom.romId,
        title: rom.title,
        slug: rom.slug,
        cover: rom.cover || "",
        files: rom.files,
        bytes: rom.files.reduce((n, file) => n + (file.size || 0), 0),
        addedAt: rom.addedAt,
      })),
    });
  }

  const libMatch = pathname.match(/^\/api\/store\/library\/(\d+)$/);
  if (req.method === "DELETE" && libMatch) {
    const romId = Number(libMatch[1]);
    await queue.removeRom(romId);
    return send(res, 200, { ok: true });
  }

  if (req.method === "POST" && pathname === "/api/store/settings") {
    const body = await readBody(req);
    const next = { ...settings };
    if (typeof body.token === "string" && body.token.trim()) next.token = body.token.trim();
    if (typeof body.deleteArchives === "boolean") next.deleteArchives = body.deleteArchives;
    if (typeof body.feedOnlyReady === "boolean") next.feedOnlyReady = body.feedOnlyReady;
    if (typeof body.storePassword === "string") next.storePassword = body.storePassword;
    if (typeof body.platformId === "number" && body.platformId > 0) next.platformId = body.platformId;
    if (typeof body.port === "number" && body.port > 0 && body.port < 65536 && body.port !== next.port) {
      next.port = body.port;
      next.portRestart = true;
    }
    await saveSettings(ROOT, next);
    Object.assign(settings, next);
    return send(res, 200, { ok: true, restart: Boolean(next.portRestart) });
  }

  if (req.method === "GET" && pathname === "/api/store/capabilities") {
    return send(res, 200, await capabilities());
  }

  return send(res, 404, { error: "no such endpoint" });
}

server.on("error", (err) => {
  console.error("[switch-store] cannot listen:", err.message);
  process.exit(1);
});

server.listen(settings.port, settings.host, () => {
  const lan = lanAddresses(settings);
  console.log("");
  console.log("  switch-store is up");
  console.log(`  storefront   http://localhost:${settings.port}`);
  for (const address of lan) console.log(`  on the LAN   ${address}`);
  console.log("");
  console.log("  In EglantinePS5: Settings > Downloads > add source > RomM");
  console.log(`    address    ${lan[0] || `http://<this-pc-ip>:${settings.port}`}`);
  console.log(`    token      ${settings.token}`);
  console.log("");
  console.log(`  catalogue    ${catalog.size()} games indexed`);
  console.log(`  library      ${library.roms.length} games ready for the console`);
  console.log("");
});
