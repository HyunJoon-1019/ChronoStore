#!/usr/bin/env python3
"""Markdown 안의 상대 링크와 이미지가 실제 파일을 가리키는지 확인한다."""
import re
import sys
from pathlib import Path
from urllib.parse import unquote

LINK = re.compile(r"!?\[[^\]]*\]\(\s*([^)\s]+)")
FENCE = re.compile(r"^\s*(```+|~~~+)")
INLINE_CODE = re.compile(r"`[^`\n]*`")
SKIP_PREFIX = ("http://", "https://", "mailto:", "#", "tel:", "data:")
SKIP_DIRS = {".git", "build", "node_modules", ".tools", "_deps", "dist"}


def strip_code(text: str) -> str:
    out = []
    fence = None
    for line in text.split("\n"):
        m = FENCE.match(line)
        if fence is None:
            if m:
                fence = m.group(1)[:3]
                out.append("")
                continue
            out.append(INLINE_CODE.sub("", line))
        else:
            if m and line.strip().startswith(fence):
                fence = None
            out.append("")
    return "\n".join(out)


def main() -> int:
    root = Path(".").resolve()
    docs = sorted(
        p for p in root.rglob("*.md")
        if not any(part in SKIP_DIRS for part in p.parts)
    )
    if not docs:
        print("검사할 Markdown 문서가 없습니다.")
        return 1

    broken = []
    checked = 0
    for md in docs:
        text = strip_code(md.read_text(encoding="utf-8"))
        rel_md = md.relative_to(root).as_posix()
        for raw in LINK.findall(text):
            if raw.startswith(SKIP_PREFIX):
                continue
            target = unquote(raw.split("#", 1)[0])
            if not target:
                continue
            checked += 1
            try:
                exists = (md.parent / target).exists()
            except OSError:
                exists = False
            if exists:
                print(f"  ok      {rel_md} -> {raw}")
            else:
                print(f"  BROKEN  {rel_md} -> {raw}")
                broken.append((rel_md, raw))

    print("---")
    print(f"문서 {len(docs)}개, 검사한 링크 {checked}개, 깨진 링크 {len(broken)}개")
    return 1 if broken else 0


if __name__ == "__main__":
    sys.exit(main())
