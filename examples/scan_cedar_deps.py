#!/usr/bin/env python3
"""Scan Cedar 10.1 release dependency metadata and compare it with the CD tree.

The scanner combines three sources of truth:

* CedarRelease/Cedar.df + Cedar.DFIncludes: the master release package/file manifest
* Top/*.df: per-package imports and derived binary/compiler artifacts (.mob/.o)
* package .require files: install/runtime Require and Run references

It writes a JSON report.  No external Python packages are required.
"""

import argparse
import collections
import json
import os
import re
import sys
import time


def read_lines(path):
    with open(path, encoding="latin1", errors="replace") as f:
        return f.readlines()


def strip_version(token):
    return re.sub(r"!\d+$", "", token)


def release_path(target, token):
    token = strip_version(token.strip().lstrip("+"))
    return target + "/" + token.replace(">", "/")


def extension(path):
    return os.path.splitext(path)[1] or "[none]"


def kind_of(path):
    ext = extension(path)
    if ext == ".o":
        return "object"
    if ext == ".require":
        return "require"
    if ext == ".mob":
        return "mob"
    if ext in (".mesa", ".c", ".h"):
        return "source"
    return "other"


def parse_df_file(path):
    entries = []
    imports = []
    current = None
    for lineno, raw in enumerate(read_lines(path), 1):
        raw = raw.rstrip("\n")
        stripped = raw.strip()
        if not stripped or stripped.startswith("--"):
            continue
        m = re.match(r"(?:Directory|Exports)\s+\[Cedar10\.1\]<([^>]+)>", stripped)
        if m:
            current = m.group(1)
            continue
        m = re.match(r"Imports\s+\[Cedar10\.1\]<Top>([^.\s>]+)\.df\b", stripped)
        if m:
            imports.append(m.group(1))
            current = None
            continue
        if current and raw[0] in " \t":
            token = stripped.split()[0]
            entries.append({
                "target": current,
                "token": token,
                "line": lineno,
            })
    return entries, imports


def printable_strings(data):
    return [x.decode("latin1") for x in re.findall(rb"[ -~]{4,}", data)]


def parse_require_file(path):
    """Return Require/Run records in a .require file.

    Tioga-formatted require files are binary containers with long printable
    command strings embedded in them.  `From /Cedar/X/` in RequireChecking
    files is a static annotation for the immediately following Run line, so
    it is modeled as a one-record package override rather than a persistent
    shell-style directory change.
    """
    try:
        data = open(path, "rb").read()
    except OSError:
        return [], False

    records = []
    checking_only = b"provided for RequireChecking only" in data
    next_package = None
    for text in printable_strings(data):
        text = text.strip().split("--")[0].strip()
        parts = [x.rstrip(";") for x in text.split()]
        if not parts:
            continue

        if parts[0] == "From" and len(parts) >= 2:
            m = re.match(r"^/Cedar/([^/]+)/?$", parts[1])
            if m:
                # Inline form: From /Cedar/X/ Run Module
                if len(parts) >= 4 and parts[2].lower() == "run":
                    for module in parse_run_modules(parts[3:]):
                        records.append({"type": "run", "module": module,
                                        "package": m.group(1), "line": text})
                else:
                    next_package = m.group(1)
            continue

        if parts[0].lower() == "require" and len(parts) >= 3:
            if parts[1].lower() == "cedar" and len(parts) >= 4:
                package, resource = parts[2], parts[3]
            else:
                package, resource = parts[1], parts[2]
            records.append({"type": "require", "package": package,
                            "resource": resource, "line": text})
            continue

        if parts[0].lower() == "run":
            run_package = next_package
            next_package = None
            for module in parse_run_modules(parts[1:]):
                records.append({"type": "run", "module": module,
                                "package": run_package, "line": text})
    return records, checking_only


def parse_run_modules(parts):
    modules = []
    unbound_list = False
    i = 0
    while i < len(parts):
        token = parts[i]
        if unbound_list:
            if token == "-x":
                unbound_list = False
            i += 1
            continue
        if token == "-u":
            unbound_list = True
            i += 1
            continue
        if token == "-p":
            i += 2
            continue
        if token.startswith("-"):
            i += 1
            continue
        modules.append(token)
        i += 1
    return modules


class ReleaseTree:
    def __init__(self, root):
        self.root = os.path.abspath(root)
        self.case_cache = {}
        self.overlays = self.read_overlays()

    def read_overlays(self):
        overlays = collections.defaultdict(set)
        if not os.path.isdir(self.root):
            return overlays
        for name in os.listdir(self.root):
            manifest = os.path.join(self.root, name, ".cedar-port-overlay-files")
            if not os.path.isfile(manifest):
                continue
            for line in read_lines(manifest):
                rel = line.strip()
                if rel:
                    overlays[name].add(rel)
        return overlays

    def exact_exists(self, rel):
        path = os.path.join(self.root, rel)
        return os.path.exists(path) or os.path.exists(path + ".Z")

    def casefold_path(self, rel):
        if rel in self.case_cache:
            return self.case_cache[rel]
        cur = self.root
        ok = True
        for part in rel.split("/"):
            exact = os.path.join(cur, part)
            if os.path.exists(exact) or os.path.exists(exact + ".Z"):
                cur = exact
                continue
            try:
                matches = [x for x in os.listdir(cur) if x.lower() == part.lower()]
            except OSError:
                matches = []
            if not matches:
                ok = False
                break
            cur = os.path.join(cur, matches[0])
        result = os.path.relpath(cur, self.root) if ok and (os.path.exists(cur) or os.path.exists(cur + ".Z")) else None
        self.case_cache[rel] = result
        return result

    def status(self, rel):
        package = rel.split("/", 1)[0]
        overlayrel = rel.split("/", 1)[1] if "/" in rel else rel
        if overlayrel in self.overlays.get(package, set()):
            return {"status": "overlay", "path": rel}
        if self.exact_exists(rel):
            return {"status": "present", "path": rel}
        folded = self.casefold_path(rel)
        if folded is not None:
            return {"status": "case_variant", "path": folded}
        return {"status": "missing", "path": rel}

    def require_status(self, package, resource):
        return self.status(package + "/" + resource + ".require")

    def module_status(self, package, module):
        if module.startswith("/"):
            return {"status": "external", "path": module}
        module = module.replace(">", "/")
        if "/" in module:
            candidates = [package + "/" + module]
        else:
            candidates = [
                package + "/sun4/" + module + ".c2c.o",
                package + "/sun4/" + module,
                package + "/" + module + ".sx.o",
                package + "/" + module,
                package + "/sun4-debug/" + module + ".c2c.o",
                package + "/sun4-debug/" + module,
            ]
        statuses = [self.status(x) for x in candidates]
        for st in statuses:
            if st["status"] in ("present", "overlay"):
                return st
        for st in statuses:
            if st["status"] == "case_variant":
                return st
        return {"status": "missing", "path": candidates[0]}


def scan(root):
    root = os.path.abspath(root)
    tree = ReleaseTree(root)
    top = os.path.join(root, "Top")

    master_includes = []
    master_df = os.path.join(root, "CedarRelease", "Cedar.df")
    for line in read_lines(master_df):
        m = re.match(r"Include \[Cedar10\.1\]<Top>([^>]+)\.df", line.strip())
        if m:
            master_includes.append(m.group(1))

    entries = {}
    packages = {}

    # Start with the generated flat release manifest.  It is authoritative for
    # source, documentation, command, require, and data files, including X11
    # whose Top/X11.df index is absent from the CD.
    flat_path = os.path.join(root, "CedarRelease", "Cedar.DFIncludes")
    for lineno, line in enumerate(read_lines(flat_path), 1):
        m = re.match(r"^(\S+)\s+\[Cedar10\.1\]<Top>(\S+)\.df\s+\[Cedar10\.1\]<([^>]+)>", line)
        if not m:
            continue
        filename, package, target = m.groups()
        rel = target + "/" + filename.replace(">", "/")
        rec = entries.setdefault(rel, {
            "path": rel, "package": package, "target": target,
            "kind": kind_of(rel), "sources": [], "lines": [],
        })
        rec["package"] = package
        rec["sources"].append("release-manifest")
        rec["lines"].append(lineno)

    # Parse the individual DF files as well.  Cedar.DFIncludes intentionally
    # omits derived .mob/.c2c.c/.o artifacts, while those artifacts are what
    # PCR actually loads.
    df_import_edges = set()
    df_import_edges_raw = 0
    top_df_names = set()
    for filename in sorted(os.listdir(top)):
        if not filename.endswith(".df"):
            continue
        package = filename[:-3]
        top_df_names.add(package)
        df_entries, imports = parse_df_file(os.path.join(top, filename))
        packages.setdefault(package, {"imports": imports})
        df_import_edges_raw += len(imports)
        for imported in imports:
            df_import_edges.add((package, imported))
        for entry in df_entries:
            rel = release_path(entry["target"], entry["token"])
            rec = entries.setdefault(rel, {
                "path": rel, "package": package, "target": entry["target"],
                "kind": kind_of(rel), "sources": [], "lines": [],
            })
            if "df" not in rec["sources"]:
                rec["sources"].append("df")
            rec["lines"].append(entry["line"])

    for rec in entries.values():
        st = tree.status(rec["path"])
        rec["status"] = st["status"]
        rec["actual_path"] = st["path"]

    # Require graph.  Scan all require files present on the CD, including files
    # in X11 whose package index is absent.
    require_edges = set()
    require_records = []
    require_file_count = 0
    checking_only_count = 0
    run_records = []
    for dirpath, dirnames, filenames in os.walk(root):
        if dirpath.endswith("/sun4") or dirpath.endswith("/sun4-debug"):
            continue
        for filename in filenames:
            if not filename.endswith(".require"):
                continue
            require_file_count += 1
            path = os.path.join(dirpath, filename)
            relpath = os.path.relpath(path, root)
            owner_package = relpath.split(os.sep)[0]
            resource = filename[:-len(".require")]
            records, checking_only = parse_require_file(path)
            checking_only_count += bool(checking_only)
            for record in records:
                record.update({
                    "owner_package": owner_package,
                    "owner_resource": resource,
                    "owner_path": relpath,
                    "checking_only": checking_only,
                })
                if record["type"] == "require":
                    require_edges.add((owner_package, record["package"]))
                    st = tree.require_status(record["package"], record["resource"])
                    record["status"] = st["status"]
                    record["actual_path"] = st["path"]
                    require_records.append(record)
                else:
                    run_package = record["package"] or owner_package
                    record["run_package"] = run_package
                    st = tree.module_status(run_package, record["module"])
                    record["status"] = st["status"]
                    record["actual_path"] = st["path"]
                    run_records.append(record)

    # Reverse dependency indexes and transitive importer counts.
    reverse_imports = collections.defaultdict(set)
    for dependent, dependency in df_import_edges:
        reverse_imports[dependency].add(dependent)

    def transitive_importers(target):
        seen = set()
        stack = list(reverse_imports[target])
        while stack:
            item = stack.pop()
            if item in seen:
                continue
            seen.add(item)
            stack.extend(reverse_imports[item] - seen)
        return seen

    reverse_requires = collections.defaultdict(set)
    for dependent, dependency in require_edges:
        reverse_requires[dependency].add(dependent)

    def transitive_requirers(target):
        seen = set()
        stack = list(reverse_requires[target])
        while stack:
            item = stack.pop()
            if item in seen:
                continue
            seen.add(item)
            stack.extend(reverse_requires[item] - seen)
        return seen

    package_rows = []
    by_package = collections.defaultdict(list)
    for rec in entries.values():
        by_package[rec["package"]].append(rec)
    all_package_names = set(by_package) | set(top_df_names) | set(master_includes)
    for package in sorted(all_package_names):
        rows = by_package.get(package, [])
        counts = collections.Counter()
        missing_by_kind = collections.Counter()
        total_by_kind = collections.Counter()
        for rec in rows:
            counts[rec["status"]] += 1
            total_by_kind[rec["kind"]] += 1
            if rec["status"] in ("missing", "case_variant", "overlay"):
                missing_by_kind[rec["kind"]] += 1
        total = len(rows)
        affected = sum(missing_by_kind.values())
        package_rows.append({
            "package": package,
            "has_top_df": package in top_df_names,
            "in_master_include": package in master_includes,
            "directory_exists": os.path.isdir(os.path.join(root, package)),
            "entries": total,
            "present": counts["present"],
            "missing": counts["missing"],
            "case_variant": counts["case_variant"],
            "overlay": counts["overlay"],
            "affected": affected,
            "percent_affected": round((affected / total * 100) if total else 0, 1),
            "missing_objects": missing_by_kind["object"],
            "missing_require": missing_by_kind["require"],
            "missing_mob": missing_by_kind["mob"],
            "missing_source": missing_by_kind["source"],
            "missing_other": missing_by_kind["other"],
            "total_objects": total_by_kind["object"],
            "total_require": total_by_kind["require"],
            "total_mob": total_by_kind["mob"],
            "total_source": total_by_kind["source"],
            "total_other": total_by_kind["other"],
            "direct_importers": len(reverse_imports[package]),
            "transitive_importers": len(transitive_importers(package)),
            "direct_requirers": len(reverse_requires[package]),
            "transitive_requirers": len(transitive_requirers(package)),
        })

    missing_imports = []
    for dependent, dependency in sorted(df_import_edges):
        if dependency not in top_df_names:
            folded = tree.casefold_path("Top/" + dependency + ".df")
            missing_imports.append({
                "dependent": dependent,
                "dependency": dependency,
                "case_variant": folded,
            })

    missing_entries = [rec for rec in entries.values() if rec["status"] != "present"]
    missing_entries.sort(key=lambda x: (x["package"], x["path"]))
    missing_require_refs = [x for x in require_records if x["status"] in ("missing", "case_variant")]
    missing_run_records = [x for x in run_records if x["status"] in ("missing", "case_variant")]

    status_counts = collections.Counter(x["status"] for x in entries.values())
    kind_missing = collections.Counter()
    kind_totals = collections.Counter()
    for rec in entries.values():
        kind_totals[rec["kind"]] += 1
        if rec["status"] != "present":
            kind_missing[rec["kind"]] += 1

    return {
        "generated_utc": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        "root": root,
        "summary": {
            "master_include_packages": len(master_includes),
            "top_df_files": len(top_df_names),
            "manifest_entries": len(entries),
            "status_counts": dict(status_counts),
            "kind_totals": dict(kind_totals),
            "kind_affected": dict(kind_missing),
            "packages_incomplete": sum(1 for x in package_rows if x["affected"]),
            "packages_total": len(package_rows),
            "df_import_edges": len(df_import_edges),
            "df_import_edges_raw": df_import_edges_raw,
            "missing_df_import_targets": sorted(set(x["dependency"] for x in missing_imports)),
            "require_files_scanned": require_file_count,
            "require_checking_only_files": checking_only_count,
            "require_edges": len(require_edges),
            "require_records": len(require_records),
            "run_records": len(run_records),
            "missing_require_records": len(missing_require_refs),
            "missing_run_records": len(missing_run_records),
        },
        "packages": package_rows,
        "missing_entries": missing_entries,
        "df_import_edges": sorted(({"dependent": a, "dependency": b} for a, b in df_import_edges), key=lambda x: (x["dependent"], x["dependency"])),
        "missing_df_imports": missing_imports,
        "require_edges": sorted(({"dependent": a, "dependency": b} for a, b in require_edges), key=lambda x: (x["dependent"], x["dependency"])),
        "require_records": require_records,
        "run_records": run_records,
        "missing_require_refs": missing_require_refs,
        "missing_run_records": missing_run_records,
    }


def main(argv):
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("root", nargs="?", default="build/.work/csl-93-16-cdrom/Cedar/release")
    parser.add_argument("-o", "--output", help="write JSON here instead of stdout")
    args = parser.parse_args(argv)
    report = scan(args.root)
    text = json.dumps(report, indent=2, sort_keys=True)
    if args.output:
        with open(args.output, "w", encoding="utf-8") as f:
            f.write(text + "\n")
    else:
        sys.stdout.write(text + "\n")
    s = report["summary"]
    print("scanned {manifest_entries} manifest entries in {packages_total} packages: "
          "{missing} missing, {case_variant} case variants, {overlay} overlay replacements".format(
              missing=s["status_counts"].get("missing", 0),
              case_variant=s["status_counts"].get("case_variant", 0),
              overlay=s["status_counts"].get("overlay", 0),
              **s), file=sys.stderr)
    return 0


if __name__ == "__main__":
    raise SystemExit(main(sys.argv[1:]))
