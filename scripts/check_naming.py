#!/usr/bin/env python3
"""Check each compilation database, collecting all fixes before changing sources."""

import argparse
import concurrent.futures
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile


SOURCE_DIRECTORIES = ("include", "tests", "examples", "benchmark", "cxx-module", "tools")
SOURCE_SUFFIXES = {".h", ".hpp", ".hh", ".cpp", ".cc", ".cxx", ".cppm"}


def source_snapshot(root):
    return {
        path: hashlib.sha256(path.read_bytes()).digest()
        for directory in SOURCE_DIRECTORIES
        for path in (root / directory).rglob("*")
        if path.is_file() and path.suffix in SOURCE_SUFFIXES
    }


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("-p", "--build-path", action="append", required=True,
                        help="build directory; repeat for each platform/feature configuration")
    parser.add_argument("--clang-tidy", default="clang-tidy")
    parser.add_argument("--clang-apply-replacements", default="clang-apply-replacements")
    parser.add_argument("-j", "--jobs", type=int, default=min(os.cpu_count() or 1, 4))
    parser.add_argument("--fix", action="store_true")
    parser.add_argument("--match", default=".*", help="regular expression selecting translation units")
    parser.add_argument("--command-match", default=".*",
                        help="regular expression selecting compile command variants")
    parser.add_argument("--output", type=Path, help="retain per-unit diagnostics and exported fixes")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be positive")
    if not shutil.which(args.clang_tidy):
        parser.error(f"clang-tidy not found: {args.clang_tidy}")
    if args.fix and not shutil.which(args.clang_apply_replacements):
        parser.error(f"clang-apply-replacements not found: {args.clang_apply_replacements}")

    root = Path(__file__).resolve().parents[1]
    selection = re.compile(args.match)
    work = []
    databases = []
    command_selection = re.compile(args.command_match)
    skipped_contracts = 0
    for build_path in args.build_path:
        database = Path(build_path).resolve()
        entries = json.loads((database / "compile_commands.json").read_text())
        selected_entries = []
        seen = set()
        database_index = len(databases)
        for entry in entries:
            command_text = entry.get("command", " ".join(entry.get("arguments", [])))
            contract = re.search(r"(?:-|/)D\s*FAIO_COMPILE_CASE=(\d+)\b", command_text)
            if contract and int(contract.group(1)) not in (0, 5):
                skipped_contracts += 1
                continue
            if not command_selection.search(command_text):
                continue
            source = Path(entry["file"])
            if not source.is_absolute():
                source = Path(entry["directory"]) / source
            source = source.resolve()
            if selection.search(str(source)):
                selected_entries.append(entry)
                if source not in seen:
                    work.append((database_index, source))
                    seen.add(source)
        databases.append(selected_entries)
    if not work:
        parser.error("no translation units matched")

    # All translation units must see identical declarations. Applying fixes while
    # other workers parse the old names leaves references in an inconsistent state.
    before = source_snapshot(root) if args.fix else None
    with tempfile.TemporaryDirectory(prefix="faio-naming-") as temporary:
        output = args.output.resolve() if args.output else Path(temporary)
        output.mkdir(parents=True, exist_ok=True)
        fixes = Path(tempfile.mkdtemp(prefix="fixes-", dir=output))
        database_paths = []
        for entries in databases:
            directory = Path(tempfile.mkdtemp(prefix="database-", dir=output))
            (directory / "compile_commands.json").write_text(json.dumps(entries))
            database_paths.append(directory)
        if skipped_contracts:
            print(f"Skipped {skipped_contracts} intentional negative compile-contract variants; "
                  "run faio_compile_contracts with CTest to verify their expected failures.")

        def check(item):
            index, (database_index, source) = item
            database = database_paths[database_index]
            command = [args.clang_tidy, "-p", str(database), str(source),
                       f"--export-fixes={fixes / f'{index}.yaml'}", "--quiet"]
            result = subprocess.run(command, cwd=root, stdout=subprocess.PIPE,
                                    stderr=subprocess.STDOUT, text=True)
            log = output / f"{index}-{source.name}.log"
            log.write_text(result.stdout)
            errors = result.returncode != 0
            warnings = len(re.findall(r"\[readability-identifier-naming\]", result.stdout))
            return source, errors, warnings, log

        with concurrent.futures.ThreadPoolExecutor(max_workers=args.jobs) as workers:
            results = list(workers.map(check, enumerate(work)))
        failures = [result for result in results if result[1]]
        warnings = sum(result[2] for result in results)
        print(f"Checked {len(results)} translation units: {len(failures)} failed, "
              f"{warnings} naming diagnostics (including repeated headers).")
        for source, _, _, log in failures:
            print(f"{source}:\n{log.read_text()}", file=sys.stderr)
        if failures:
            print("No fixes applied: resolve compilation errors first.", file=sys.stderr)
            return 2
        if not args.fix:
            for source, _, count, log in results:
                if count:
                    print(f"{source}:\n{log.read_text()}")
            return 1 if warnings else 0
        if source_snapshot(root) != before:
            print("No fixes applied: source files changed while checks ran.", file=sys.stderr)
            return 2
        applied = subprocess.run([args.clang_apply_replacements, str(fixes)], cwd=root)
        if applied.returncode:
            return applied.returncode
        print("Collected fixes applied. Rebuild every configuration and check again; "
              "dependent template references and inactive branches need separate coverage.")
    return 0


if __name__ == "__main__":
    sys.exit(main())
