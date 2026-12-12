"""Collect the material classifications the Haiku helpers returned into one table.
   python tex_classes.py <pbr/all dir> <workflow transcript dir> [more dirs]

Each helper looked at one card (tools/tex_cards.py) and answered with a fixed set of fields; a workflow run keeps the
answers in <transcript dir>/journal.jsonl. This merges them into <pbr/all>/classes.tsv, one line per texture:
number, hash, material, materials_present, metal_parts, layout, shine, relief, confidence, note, path.
Lines already in classes.tsv are kept; a newer answer for the same number replaces the old one. The directories read are
remembered in <pbr/all>/classes.sources.txt so the table can be rebuilt."""
import sys, json, pathlib, collections

FIELDS = ["material", "materials_present", "metal_parts", "layout", "shine", "relief", "confidence", "note"]

def main():
    root = pathlib.Path(sys.argv[1]); out = root / "classes.tsv"; srcfile = root / "classes.sources.txt"
    index = {}
    for l in open(root / "cards" / "index.tsv", encoding="utf-8").read().splitlines()[1:]:
        p = l.split("\t"); index[int(p[0])] = (p[1], p[3])
    rows = {}
    if out.exists():
        for l in out.read_text(encoding="utf-8").splitlines()[1:]:
            p = l.split("\t"); rows[int(p[0])] = p
    sources = srcfile.read_text(encoding="utf-8").splitlines() if srcfile.exists() else []
    new = 0
    for d in sys.argv[2:]:
        if d not in sources: sources.append(d)
        j = pathlib.Path(d) / "journal.jsonl"
        if not j.exists(): print("no journal in", d); continue
        for l in open(j, encoding="utf-8"):
            try: r = json.loads(l)
            except Exception: continue
            v = r.get("result") if r.get("type") == "result" else None
            if not isinstance(v, dict) or "material" not in v or v.get("number") not in index: continue
            n = v["number"]; hh, path = index[n]
            vals = [",".join(v.get(k, [])) if isinstance(v.get(k), list) else str(v.get(k, "")).replace("\t", " ").replace("\n", " ") for k in FIELDS]
            new += n not in rows; rows[n] = ["%05d" % n, hh] + vals + [path]
    with open(out, "w", encoding="utf-8", newline="\n") as f:
        f.write("number\thash\t" + "\t".join(FIELDS) + "\tpath\n")
        for n in sorted(rows): f.write("\t".join(rows[n]) + "\n")
    srcfile.write_text("\n".join(sources) + "\n", encoding="utf-8")
    c = collections.Counter(r[2] for r in rows.values()); conf = collections.Counter(r[8] for r in rows.values())
    print("%d classified (%d new) of %d; confidence %s" % (len(rows), new, len(index), dict(conf)))
    print("materials:", ", ".join("%s %d" % kv for kv in c.most_common()))

if __name__ == "__main__":
    main()
