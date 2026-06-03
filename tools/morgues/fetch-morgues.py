#!/usr/bin/env python3
"""
Fetch DCSS 0.34 tournament morgue files for Minotaur winning games.

Two ways to discover games:
  * combo  (default, fast):  scrape the Combo High Scores page (~18 Mi wins).
  * full   (slow, complete): crawl every player page's "Won Games" table.

Each candidate morgue is downloaded and parsed to confirm species + win +
rune count, so you can filter precisely (e.g. only 3-rune Minotaur wins).

Stdlib only. Examples:
  python3 fetch_minotaur_morgues.py                      # all Minotaur wins (combo page)
  python3 fetch_minotaur_morgues.py --runes 3            # only 3-rune Minotaur wins
  python3 fetch_minotaur_morgues.py --species "Minotaur" --source full --max-players 400
  python3 fetch_minotaur_morgues.py --limit 15 -o ./morgues
"""

import argparse, os, re, sys, time, urllib.request

BASE   = "https://crawl.develz.org/tournament/0.34"
COMBO  = f"{BASE}/combo-high-scores.html"
RANKS  = f"{BASE}/all-players-ranks.html"
UA     = "Mozilla/5.0 (morgue-fetcher; research; contact: you@example.com)"

MORGUE_RE = re.compile(r'https?://[^\s"\'<>]+?/morgue[^\s"\'<>]*?-\d{8}-\d{6}\.txt')
PLAYER_RE = re.compile(r'/tournament/0\.34/players/([A-Za-z0-9_\-]+)\.html')


def http_get(url, retries=3, timeout=30):
    last = None
    for attempt in range(retries):
        try:
            req = urllib.request.Request(url, headers={"User-Agent": UA})
            with urllib.request.urlopen(req, timeout=timeout) as r:
                return r.read().decode("utf-8", "replace")
        except Exception as e:                       # network hiccups, 5xx, etc.
            last = e
            time.sleep(1.5 * (attempt + 1))
    print(f"  ! giving up on {url}: {last}", file=sys.stderr)
    return None


def discover_combo(delay):
    html = http_get(COMBO)
    return sorted(set(MORGUE_RE.findall(html))) if html else []


def discover_full(delay, max_players):
    html = http_get(RANKS)
    if not html:
        return []
    players = sorted(set(PLAYER_RE.findall(html)))
    if max_players:
        players = players[:max_players]
    print(f"  crawling {len(players)} player pages...", file=sys.stderr)
    urls = set()
    for i, p in enumerate(players, 1):
        page = http_get(f"{BASE}/players/{p}.html")
        if page:
            urls.update(MORGUE_RE.findall(page))
        if i % 25 == 0:
            print(f"   ...{i}/{len(players)} pages, {len(urls)} morgue links", file=sys.stderr)
        time.sleep(delay)
    return sorted(urls)


def parse_morgue(text):
    """Return dict with species, background, is_win, runes (or None)."""
    info = {"species": None, "background": None, "is_win": False, "runes": None}
    m = re.search(r"Began as a[n]? (.+?) (\w+) on ", text)
    if m:
        # species may be two words (e.g. "Deep Elf", "Demonspawn"); background is last token
        info["species"] = m.group(1).strip()
        info["background"] = m.group(2).strip()
    info["is_win"] = bool(re.search(r"Escaped with the Orb", text))
    em = re.search(r"Escaped with the Orb", text)
    if em:
        tail = text[em.end():em.end() + 200]
        rm = re.search(r"and\s+(\d+)\s+runes?", tail)
        info["runes"] = int(rm.group(1)) if rm else 0
    return info


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-o", "--outdir", default="minotaur_morgues_0.34")
    ap.add_argument("--species", default="Minotaur",
                    help="species name to keep (substring match; default Minotaur)")
    ap.add_argument("--runes", type=int, default=None,
                    help="keep only wins with EXACTLY this many runes (e.g. 3)")
    ap.add_argument("--min-runes", type=int, default=None)
    ap.add_argument("--source", choices=["combo", "full"], default="combo")
    ap.add_argument("--max-players", type=int, default=None,
                    help="(full source) cap player pages crawled")
    ap.add_argument("--limit", type=int, default=None, help="stop after N saved morgues")
    ap.add_argument("--delay", type=float, default=0.7, help="seconds between requests")
    args = ap.parse_args()

    os.makedirs(args.outdir, exist_ok=True)

    print(f"[1/3] discovering games via '{args.source}' source...", file=sys.stderr)
    candidates = (discover_full(args.delay, args.max_players)
                  if args.source == "full" else discover_combo(args.delay))
    print(f"      {len(candidates)} candidate morgue URLs", file=sys.stderr)

    print("[2/3] fetching + filtering morgues...", file=sys.stderr)
    kept, index = 0, []
    for url in candidates:
        text = http_get(url)
        time.sleep(args.delay)
        if not text:
            continue
        info = parse_morgue(text)
        if args.species.lower() not in (info["species"] or "").lower():
            continue
        if not info["is_win"]:
            continue
        if args.runes is not None and info["runes"] != args.runes:
            continue
        if args.min_runes is not None and (info["runes"] or 0) < args.min_runes:
            continue

        fname = url.rsplit("/", 1)[-1]
        with open(os.path.join(args.outdir, fname), "w", encoding="utf-8") as f:
            f.write(text)
        kept += 1
        index.append((fname, info["species"], info["background"], info["runes"], url))
        print(f"      saved {fname}  ({info['species']} {info['background']}, "
              f"{info['runes']} runes)", file=sys.stderr)
        if args.limit and kept >= args.limit:
            break

    print("[3/3] writing index.csv", file=sys.stderr)
    with open(os.path.join(args.outdir, "index.csv"), "w", encoding="utf-8") as f:
        f.write("file,species,background,runes,url\n")
        for row in index:
            f.write(",".join(str(x) for x in row) + "\n")

    print(f"\nDone: {kept} morgue(s) saved to {args.outdir}/", file=sys.stderr)


if __name__ == "__main__":
    main()