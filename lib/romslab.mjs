// Reading romslab. Two levels on purpose:
//   1. the WordPress REST API gives the whole catalogue cheaply (10k posts, 100 a page)
//   2. a single post's HTML gives the actual file links, because the theme injects them
//      outside the post content that REST returns.
// Nothing here downloads a ROM - it only finds out what exists and where.

import { request, decodeEntities, stripTitle, sleep } from "./util.mjs";
import { classifyLink } from "./hosts.mjs";

const HOST_RE =
  /https?:\/\/[^"'\s<>]+\.(?:rar|zip|7z|nsp|xci|nsz|nup)(?:\?[^"'\s<>]*)?/gi;

export async function postsPage(base, { page = 1, perPage = 100, search = "" } = {}) {
  const q = new URLSearchParams({
    per_page: String(perPage),
    page: String(page),
    orderby: "date",
    order: "desc",
    _fields: "id,slug,link,title,date,featured_media",
  });
  if (search) q.set("search", search);
  const res = await request(`${base}/wp-json/wp/v2/posts?${q}`);
  if (res.status === 400) return { items: [], total: 0, pages: 0 };
  if (!res.ok) throw new Error(`catalogue page ${page}: HTTP ${res.status}`);
  const items = await res.json();
  return {
    items,
    total: Number(res.headers.get("x-wp-total") || 0),
    pages: Number(res.headers.get("x-wp-totalpages") || 0),
  };
}

// One request per 100 posts instead of one per post.
export async function mediaUrls(base, ids) {
  const out = new Map();
  const clean = [...new Set(ids.filter((id) => Number(id) > 0))];
  for (let i = 0; i < clean.length; i += 100) {
    const chunk = clean.slice(i, i + 100);
    const q = new URLSearchParams({
      include: chunk.join(","),
      per_page: "100",
      _fields: "id,source_url",
    });
    const res = await request(`${base}/wp-json/wp/v2/media?${q}`);
    if (!res.ok) continue;
    for (const media of await res.json()) out.set(media.id, media.source_url);
  }
  return out;
}

export function isSwitchPost(post) {
  const slug = post.slug || "";
  const title = stripTitle(post.title?.rendered || "");
  if (/ps5|ps4|retro|pc-?games?|emulator/i.test(slug)) return false;
  return (
    /switch/i.test(slug) &&
    (/(nsp|xci|nsz|nup)/i.test(slug) || /(NSP|XCI|NSZ|NUP)/.test(title))
  );
}

// What formats the post advertises, from its slug/title.
export function formatsOf(post) {
  const text = `${post.slug || ""} ${stripTitle(post.title?.rendered || "")}`.toLowerCase();
  const out = [];
  for (const f of ["nsp", "xci", "nsz", "nup"]) if (text.includes(f)) out.push(f.toUpperCase());
  return out.length ? out : ["NSP"];
}

// The whole post page: download anchors, their labels, and a version if we can see one.
export async function fetchPost(base, link) {
  const res = await request(link, { headers: { Accept: "text/html" } });
  if (!res.ok) throw new Error(`post ${link}: HTTP ${res.status}`);
  const html = await res.text();
  return parsePost(html);
}

export function parsePost(html) {
  const links = [];
  const seen = new Set();

  const anchorRe = /<a\b[^>]*href=["']([^"']+)["'][^>]*>([\s\S]{0,200}?)<\/a>/gi;
  let m;
  while ((m = anchorRe.exec(html))) {
    // romslab wraps some href values across lines; whitespace inside a URL
    // makes every downstream resolver fail (curl: "URL using bad/illegal
    // format or missing URL"). Strip it, like a browser would.
    const href = decodeEntities(m[1]).replace(/\s+/g, "");
    const label = decodeEntities(m[2].replace(/<[^>]+>/g, " "))
      .replace(/\s+/g, " ")
      .trim();
    if (!/^https?:\/\//i.test(href)) continue;
    if (!classifyLink(href)) continue;
    const key = `${href}`;
    if (seen.has(key)) continue;
    seen.add(key);
    links.push({ url: href, label: label || "Download", ...classifyLink(href, label) });
  }

  // Some hosts are linked by bare URL in the body rather than an anchor.
  for (const match of html.matchAll(HOST_RE)) {
    const href = decodeEntities(match[0]).replace(/\s+/g, "");
    if (seen.has(href)) continue;
    seen.add(href);
    links.push({ url: href, label: "Download", ...classifyLink(href) });
  }

  // Version: only from an update link's own name. The page carries unrelated
  // "Version: 1.10.0" strings from the theme, and trusting those lied on every
  // single post.
  let version = "";
  for (const link of links) {
    if (link.kind !== "update") continue;
    const hay = `${link.label} ${decodeURIComponent(link.url)}`;
    const match = hay.match(/update[_\- ]*v?(\d+(?:\.\d+)+)/i);
    if (match) version = match[1];
  }

  return { links, version };
}

// Crawl the catalogue. Saves every N pages so a killed run is not wasted.
export async function crawlCatalog({
  base,
  store,
  onProgress = () => {},
  maxPages = Infinity,
  pageDelay = 250,
  search = "",
}) {
  const perPage = 100;
  let page = 1;
  let pages = Infinity;
  let total = 0;
  let added = 0;
  const known = store.snapshot();

  while (page <= pages && page <= maxPages) {
    const { items, total: t, pages: p } = await postsPage(base, { page, perPage, search });
    pages = p || pages;
    total = t || total;
    if (!items.length) break;

    const switchy = items.filter(isSwitchPost);
    const covers = await mediaUrls(
      base,
      switchy.map((post) => post.featured_media),
    );

    for (const post of switchy) {
      const entry = {
        id: `wp${post.id}`,
        wpId: post.id,
        slug: post.slug,
        title: stripTitle(post.title?.rendered || post.slug),
        url: post.link,
        date: post.date,
        cover: covers.get(post.featured_media) || "",
        formats: formatsOf(post),
        links: null, // filled in lazily, when a game is opened or queued
        version: "",
      };
      if (!known.get(entry.id)) added += 1;
      store.upsert(entry);
    }

    onProgress({ page, pages, total, indexed: store.size(), added });
    if (page % 5 === 0) await store.flush();
    page += 1;
    await sleep(pageDelay);
  }

  await store.flush();
  return { indexed: store.size(), pages: Math.min(page - 1, pages || page - 1) };
}
