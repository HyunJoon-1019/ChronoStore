#!/usr/bin/env python3
"""Markdown 코드 블록의 펜스가 짝이 맞는지, 줄에 홀로 있는지 확인한다."""
import re
import sys
from pathlib import Path

FENCE_ONLY = re.compile(r"^(```+|~~~+)\s*\S*\s*$")
HAS_FENCE = re.compile(r"(```+|~~~+)")
QUOTE = re.compile(r"^\s*(>\s?)+")
SKIP_DIRS = {".git", "build", "node_modules", ".tools", "_deps", "dist"}


def check(md: Path, root: Path):
    lines = md.read_text(encoding="utf-8").split("\n")
    rel = md.relative_to(root).as_posix()
    problems = []
    fence = None
    opened_at = None
    count = 0

    for lineno, raw in enumerate(lines, 1):
        line = QUOTE.sub("", raw).strip()
        if not HAS_FENCE.search(line):
            continue
        if not FENCE_ONLY.match(line):
            problems.append((lineno, "펜스가 줄 끝/중간에 붙어 있습니다", raw.strip()))
            continue
        count += 1
        mark = HAS_FENCE.search(line).group(1)[:3]
        if fence is None:
            fence, opened_at = mark, lineno
        elif line.startswith(fence):
            fence, opened_at = None, None

    if fence is not None:
        problems.append((opened_at, "이 블록이 닫히지 않았습니다", lines[opened_at - 1].strip()))
    return rel, count, problems


def main() -> int:
    root = Path(".").resolve()
    docs = sorted(
        p for p in root.rglob("*.md")
        if not any(part in SKIP_DIRS for part in p.parts)
    )
    if not docs:
        print("검사할 Markdown 문서가 없습니다.")
        return 1

    total = 0
    failed = 0
    for md in docs:
        rel, count, problems = check(md, root)
        total += count
        if not problems:
            print(f"  ok      {rel}  (펜스 {count}개)")
            continue
        failed += 1
        for lineno, why, text in problems:
            print(f"  FAIL    {rel}:{lineno}  {why}")
            print(f"          {text[:120]}")

    print("---")
    print(f"문서 {len(docs)}개, 펜스 {total}개, 문제 있는 문서 {failed}개")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
