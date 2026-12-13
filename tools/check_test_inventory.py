#!/usr/bin/env python3
"""G0 test inventory: every source is registered exactly once in its target.

A packet can be complete on disk and still be dead code: the sources exist,
the tests exist, but no CMake target compiles them (packet O vanished this
way while the ledger reported it merged). This gate fails the host build when

  * a src/**/*.cpp is in no add_executable()/target_sources() list,
  * a tests/unit/test_*.cpp is not in the unit target,
  * a source is listed twice in the same target.

Conditional registration (if(CMAKE_SYSROOT), if(FFmpeg_FOUND), ...) counts:
the file is wired into a target, which is what this gate can prove. Whether
that target is built on this host is the build profile's job, not this gate's.

Usage:
  tools/check_test_inventory.py              # check the repo
  tools/check_test_inventory.py --self-test  # check the checker on temp trees
"""

import argparse
import re
import sys
import tempfile
from pathlib import Path

SOURCE_SUFFIXES = (".cpp", ".cc", ".cxx", ".c")
COMMAND_RE = re.compile(r"\b(add_executable|target_sources)\s*\(")


def strip_comments(text):
    """Drop CMake # comments (# only outside a quoted string)."""
    out = []
    in_quote = False
    i = 0
    while i < len(text):
        c = text[i]
        if c == '"':
            in_quote = not in_quote
        elif c == "#" and not in_quote:
            while i < len(text) and text[i] != "\n":
                i += 1
            continue
        out.append(c)
        i += 1
    return "".join(out)


def branch_contexts(text):
    """(offset, branch path) per line: if()/elseif()/else()/endif() nesting.

    Sources registered in alternative branches of one if() are not duplicates;
    the same source twice in one branch is.
    """
    contexts = []
    stack = []
    offset = 0
    for line in text.splitlines(keepends=True):
        stripped = line.lstrip()
        if stripped.startswith(("endif(", "endif (")):
            if stack:
                stack.pop()
        contexts.append((offset, tuple(stack)))
        if stripped.startswith(("if(", "if (")):
            stack.append(0)
        elif stack and stripped.startswith(("elseif(", "elseif (", "else(", "else (")):
            stack[-1] += 1
        offset += len(line)
    return contexts


def context_at(contexts, offset):
    current = ()
    for start, branch in contexts:
        if start > offset:
            break
        current = branch
    return current


def parse_targets(text):
    """target name -> [(source path, conditional branch)] registrations."""
    text = strip_comments(text)
    contexts = branch_contexts(text)
    targets = {}
    i = 0
    while True:
        match = COMMAND_RE.search(text, i)
        if not match:
            return targets
        branch = context_at(contexts, match.start())
        depth = 1
        in_quote = False
        j = match.end()
        while j < len(text) and depth:
            c = text[j]
            if c == '"':
                in_quote = not in_quote
            elif not in_quote:
                if c == "(":
                    depth += 1
                elif c == ")":
                    depth -= 1
            j += 1
        tokens = text[match.end(): j - 1].split()
        if tokens:
            files = [(t, branch) for t in tokens[1:] if t.endswith(SOURCE_SUFFIXES)]
            targets.setdefault(tokens[0], []).extend(files)
        i = j


def inventory_errors(root, unit_target="unit"):
    cmake = root / "CMakeLists.txt"
    if not cmake.is_file():
        return [f"missing {cmake}"]
    targets = parse_targets(cmake.read_text())

    errors = []
    registered = set()
    for name, registrations in targets.items():
        seen = set()
        for path, branch in registrations:
            if (path, branch) in seen:
                errors.append(f"{name}: {path} registered twice in one target")
            seen.add((path, branch))
            registered.add(path)

    for path in sorted((root / "src").rglob("*.cpp")):
        rel = path.relative_to(root).as_posix()
        if rel not in registered:
            errors.append(f"src source in no CMake target: {rel}")

    unit = {path for path, _ in targets.get(unit_target, ())}
    for path in sorted((root / "tests" / "unit").glob("test_*.cpp")):
        rel = path.relative_to(root).as_posix()
        if rel not in unit:
            errors.append(f"unit test not in {unit_target} target: {rel}")
    return errors


def report(root, errors, unit_target):
    if errors:
        for error in errors:
            print(f"inventory: FAIL: {error}", file=sys.stderr)
        return 1
    sources = len(list((root / "src").rglob("*.cpp")))
    tests = len(list((root / "tests" / "unit").glob("test_*.cpp")))
    print(f"inventory: OK ({sources} src sources, {tests} unit tests registered)")
    return 0


CLEAN_CMAKE = """\
add_executable(silo src/a.cpp)
add_executable(unit tests/unit/test_a.cpp src/a.cpp)
add_test(NAME unit COMMAND unit)
"""


def self_test():
    """Each case writes a throwaway tree; the checker must accept or refuse it."""
    cases = [
        ("clean", CLEAN_CMAKE, {"src/a.cpp": "", "tests/unit/test_a.cpp": ""}, False),
        ("missing source", CLEAN_CMAKE,
         {"src/a.cpp": "", "src/b.cpp": "", "tests/unit/test_a.cpp": ""}, True),
        ("missing test", CLEAN_CMAKE,
         {"src/a.cpp": "", "tests/unit/test_a.cpp": "", "tests/unit/test_b.cpp": ""}, True),
        ("duplicate registration",
         "add_executable(silo src/a.cpp src/a.cpp)\n"
         "add_executable(unit tests/unit/test_a.cpp)\n",
         {"src/a.cpp": "", "tests/unit/test_a.cpp": ""}, True),
        ("conditional registration",
         "if(FFmpeg_FOUND)\n  target_sources(silo PRIVATE src/a.cpp)\nendif()\n"
         "add_executable(unit tests/unit/test_a.cpp)\n",
         {"src/a.cpp": "", "tests/unit/test_a.cpp": ""}, False),
        ("alternative branches are not duplicates",
         "add_executable(silo src/a.cpp)\n"
         "if(CMAKE_SYSROOT)\n  target_sources(silo PRIVATE src/b.cpp)\nelse()\n"
         "  target_sources(silo PRIVATE src/b.cpp src/c.cpp)\nendif()\n"
         "add_executable(unit tests/unit/test_a.cpp)\n",
         {"src/a.cpp": "", "src/b.cpp": "", "src/c.cpp": "",
          "tests/unit/test_a.cpp": ""}, False),
        ("same branch twice",
         "add_executable(silo src/a.cpp)\nif(FFmpeg_FOUND)\n"
         "  target_sources(silo PRIVATE src/b.cpp)\n"
         "  target_sources(silo PRIVATE src/b.cpp)\nendif()\n"
         "add_executable(unit tests/unit/test_a.cpp)\n",
         {"src/a.cpp": "", "src/b.cpp": "", "tests/unit/test_a.cpp": ""}, True),
        ("comment is not registration",
         "add_executable(unit tests/unit/test_a.cpp)\n# add_executable(silo src/a.cpp)\n",
         {"src/a.cpp": "", "tests/unit/test_a.cpp": ""}, True),
    ]
    with tempfile.TemporaryDirectory(prefix="silo-inventory-selftest-") as tmp:
        base = Path(tmp)
        failed = 0
        for name, cmake, files, want_error in cases:
            root = base / name.replace(" ", "-")
            (root / "CMakeLists.txt").parent.mkdir(parents=True, exist_ok=True)
            (root / "CMakeLists.txt").write_text(cmake)
            for rel, content in files.items():
                path = root / rel
                path.parent.mkdir(parents=True, exist_ok=True)
                path.write_text(content)
            errors = inventory_errors(root)
            ok = bool(errors) == want_error
            print(f"inventory self-test: {name}: {'ok' if ok else 'FAIL'}" +
                  ("" if ok else f" ({errors})"), file=sys.stdout if ok else sys.stderr)
            failed += 0 if ok else 1
    if failed:
        print(f"inventory self-test: {failed} case(s) failed", file=sys.stderr)
        return 1
    print("inventory self-test: OK")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--root", type=Path,
                        default=Path(__file__).resolve().parent.parent,
                        help="repo root containing CMakeLists.txt, src/ and tests/")
    parser.add_argument("--unit-target", default="unit",
                        help="CMake target that must contain every tests/unit/test_*.cpp")
    parser.add_argument("--self-test", action="store_true",
                        help="check the checker against temp trees instead of this repo")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    return report(args.root, inventory_errors(args.root, args.unit_target), args.unit_target)


if __name__ == "__main__":
    sys.exit(main())
