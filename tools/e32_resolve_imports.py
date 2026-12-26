"""用 SymbianSource 公开 ABI 导出表解析原程序的导入 ordinal。"""

from __future__ import annotations

import argparse
import json
import re
import urllib.request
from pathlib import Path


SOURCES = {
    "euser": "kernel/eka/eabi/euseru.def",
    "efsrv": "userlibandfileserver/fileserver/eabi/efsrvu.def",
    "dfpaeabi": "kernel/eka/compsupp/eabi/dfpaeabiu.def",
    "drtaeabi": "kernel/eka/compsupp/eabi/drtaeabiu.def",
    "scppnwdl": "kernel/eka/compsupp/eabi/scppnwdlu.def",
}
BASE = "https://raw.githubusercontent.com/SymbianSource/oss.FCL.sf.os.kernelhwsrv/master/"


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--directory", type=Path, required=True)
    arguments = parser.parse_args()
    directory = arguments.directory.resolve()
    report = json.loads((directory / "image-report.json").read_text(encoding="utf-8"))
    definitions = {}
    provenance = {}
    for library, relative in SOURCES.items():
        url = BASE + relative
        request = urllib.request.Request(url, headers={"User-Agent": "tiandidao-port"})
        raw = urllib.request.urlopen(request, timeout=30).read()
        (directory / (library + "u.def")).write_bytes(raw)
        text = raw.decode("utf-8-sig")
        table = {}
        for line in text.splitlines():
            match = re.match(r"\s*(\S+)\s+@\s+(\d+)\s+NONAME(?:\s*;\s*(.*))?", line)
            if match:
                table[int(match[2])] = {"symbol": match[1], "description": match[3] or ""}
        definitions[library] = table
        provenance[library] = url
    resolved = []
    for block in report["imports"]:
        library = block["dll"].split("{")[0].lower()
        table = definitions.get(library, {})
        entries = [{**entry, **table.get(entry["ordinal"], {})} for entry in block["entries"]]
        resolved.append({"dll": block["dll"], "entries": entries, "source": provenance.get(library)})
    result = {"sources": provenance, "imports": resolved}
    (directory / "resolved-imports.json").write_text(json.dumps(result, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")
    for block in resolved:
        symbols = {e["ordinal"]: e.get("symbol", "?") for e in block["entries"]}
        print(block["dll"], len(block["entries"]), len(symbols), symbols)


if __name__ == "__main__":
    main()
