#!/usr/bin/env python3
"""Validate the legacy pub lint report used by the coroutine CI."""

import json
import sys


LEXICAL_PREFIX = "incomplete: "


def main(argv):
    if len(argv) != 3:
        print("usage: check_lint_coverage.py REPORT STATUS", file=sys.stderr)
        return 2
    try:
        with open(argv[1], encoding="utf-8") as handle:
            report = json.load(handle)
        status = int(argv[2])
        coverage = report["coverage"]
        files = coverage["files_scanned"]
        partial = coverage["partial_files"]
        findings = report["findings"]
        if (report.get("schema_version") != 1 or type(files) is not int or files <= 0
                or not isinstance(partial, list) or not isinstance(findings, list)):
            raise ValueError("invalid lint coverage report")
        if status not in (0, 2):
            raise ValueError(f"lint failed with status {status}")
        gaps = set()
        for finding in findings:
            if not isinstance(finding, dict):
                raise ValueError("invalid lint finding")
            if finding.get("rule") != "T000":
                continue
            message = finding.get("message", "")
            path = finding.get("file")
            if not isinstance(path, str) or not path or not message.startswith(LEXICAL_PREFIX):
                raise ValueError("T000 reported an input error")
            gaps.add(path)
        if set(partial) != gaps or (status == 2) != bool(gaps):
            raise ValueError("lint coverage and exit status do not match")
        if partial:
            print(f"::warning::lint coverage incomplete: {len(partial)} of {files} C++ files")
        print(f"lint coverage: files={files}, partial={len(partial)}, findings={len(findings)}")
        return 0
    except (OSError, ValueError, KeyError, TypeError, json.JSONDecodeError) as error:
        print(f"lint coverage: {error}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv))
