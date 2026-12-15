#!/usr/bin/env python3
"""Record production Go config and project-record decoder errors.

The recorder copies internal/engine into a temporary directory, adds a package
engine test there, and runs only that test.  The generated golden replaces the
temporary paths with P, so cpp/tests/audit_test.cpp can use independent temp
files while comparing every production error byte.
"""

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]
GOLDEN = ROOT / "cpp/tests/goldens/json_decode_corpus.golden"

TEST = r'''package engine

import (
    "encoding/hex"
    "fmt"
    "os"
    "path/filepath"
    "testing"
)

func TestRecordJsonDecodeCorpus(t *testing.T) {
    cases := []string{
        "", " ", "[", "{", "[1", "{\"a\":1", "x", "nullx", "[]x", "{}x",
        "\"a\nb\"", "\"a\x01b\"", "\"a\\q\"", "\"a\\u12\"", "\"a\\u12g4\"", "\"a\\uZZZZ\"", "\"a\\\"", "\"a",
        "-", "[-]", "[1.]", "[1.e]", "[1e]", "[1e+]", "[1e-]", "[1ex]", "[01]", "[1..2]", "[1.}]",
        "[tru]", "[fal]", "[nul]", "[true false]", "[1 2]", "[, ]", "[1,]", "{a:1}", "{\"a\"}", "{\"a\" 1}", "{\"a\":}", "{\"a\":1 \"b\":2}", "{\"a\":1,}",
        "[\"a\",]", "[\"a\" \"b\"]", "{\"a\": [}", "{\"a\": \"\\u0000\"}", "[\"\\uD800\"]", "[\"\\uD800\\uDC00\"]", "[\"\\uD800\\uZZZZ\"]",
        "[]", "{}", "true", "false", "\"s\"", "42", "1.5", "null", "[1]", "{\"file\":1}",
        "{\"zzz\":1}", "{\"min_free_bytes\":18446744073709551616}", "{\"down\":1}", "{\"project_paths\":{}}",
    }
    root := t.TempDir()
    projects := filepath.Join(root, "projects")
    if err := os.MkdirAll(projects, 0700); err != nil { t.Fatal(err) }
    for i, input := range cases {
        path := filepath.Join(root, fmt.Sprintf("config-%02d.json", i))
        if err := os.WriteFile(path, []byte(input), 0600); err != nil { t.Fatal(err) }
        _, err := loadConfig(path)
        result("config", i, input, err)

        name := fmt.Sprintf("decode-%02d", i)
        record := filepath.Join(projects, name+".json")
        if err := os.WriteFile(record, []byte(input), 0600); err != nil { t.Fatal(err) }
        _, err = loadProject(&Config{Projects: projects, ProjectPaths: []string{root}}, name)
        result("project", i, input, err)
    }
}

func result(consumer string, index int, input string, err error) {
    if err == nil { fmt.Printf("%s %02d %s OK\n", consumer, index, hex.EncodeToString([]byte(input))); return }
    fmt.Printf("%s %02d %s %s\n", consumer, index, hex.EncodeToString([]byte(input)), err)
}
'''


def main() -> None:
    parser = argparse.ArgumentParser()
    parser.add_argument("--output", type=Path, default=GOLDEN)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=ROOT) as tmp:
        copied = Path(tmp) / "engine"
        shutil.copytree(ROOT / "internal/engine", copied)
        (copied / "json_decode_corpus_record_test.go").write_text(TEST)
        env = dict(os.environ, GO111MODULE="on")
        run = subprocess.run(
            ["go", "test", "-count=1", "-run", "^TestRecordJsonDecodeCorpus$", "-v", "./" + Path(tmp).name + "/engine"],
            cwd=ROOT, env=env, text=True, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, check=False,
        )
        if run.returncode:
            raise SystemExit(run.stdout)
        lines = []
        for line in run.stdout.splitlines():
            if line.startswith(("config ", "project ")):
                lines.append(re.sub(r"/tmp/TestRecordJsonDecodeCorpus[^/]+/001", "P", line))
        if len(lines) != 126:
            raise SystemExit(f"recorder produced {len(lines)} rows, expected 126\n{run.stdout}")
        args.output.write_text("\n".join(lines) + "\n")


if __name__ == "__main__":
    main()
