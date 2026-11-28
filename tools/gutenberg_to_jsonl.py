#!/usr/bin/env python3
"""Split a Project Gutenberg plain-text book into JSONL documents.

Each paragraph (text separated by blank lines) becomes one document with
an id, the chapter heading it belongs to, and the paragraph text. The
Gutenberg header and license footer are dropped.

Usage:
  curl -o pg2701.txt https://www.gutenberg.org/cache/epub/2701/pg2701.txt
  python3 tools/gutenberg_to_jsonl.py pg2701.txt > moby.jsonl
"""
import json
import re
import sys


def main(path):
    text = open(path, encoding="utf-8", errors="replace").read()
    start = re.search(r"\*\*\* ?START OF (THE|THIS) PROJECT GUTENBERG EBOOK.*?\*\*\*", text)
    end = re.search(r"\*\*\* ?END OF (THE|THIS) PROJECT GUTENBERG EBOOK", text)
    if start:
        text = text[start.end():]
    if end:
        text = text[: end.start() - (start.end() if start else 0)]
    chapter = ""
    n = 0
    for para in re.split(r"\n\s*\n", text):
        para = " ".join(para.split())
        if not para:
            continue
        if re.match(r"^(CHAPTER|Chapter|BOOK|Book|PART|Part)\b", para) and len(para) < 120:
            chapter = para
            continue
        n += 1
        doc = {"id": str(n), "chapter": chapter, "body": para, "words": len(para.split())}
        sys.stdout.write(json.dumps(doc, ensure_ascii=False) + "\n")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: gutenberg_to_jsonl.py book.txt")
    main(sys.argv[1])
