#!/usr/bin/env python3
#
#  Copyright 2026 - RiiK
#
#  Licensed under the Apache License, Version 2.0 (the "License");
#  you may not use this file except in compliance with the License.
#  You may obtain a copy of the License at
#
#      http://www.apache.org/licenses/LICENSE-2.0
#
#  Unless required by applicable law or agreed to in writing, software
#  distributed under the License is distributed on an "AS IS" BASIS,
#  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
#  See the License for the specific language governing permissions and
#  limitations under the License.

"""C++ header/enum parsing, patching, and dump.cs target loading."""

from pathlib import Path
import re
from typing import Dict, List, Optional, Set, Tuple

import dump_parser

from .registry import TRACKED_ENUMS, TRACKED_FIELDS, TRACKED_METHODS

_BLOCK_COMMENT_RE = re.compile(r"/\*.*?\*/", re.S)
_LINE_COMMENT_RE = re.compile(r"//[^\n]*")
_SIG_USAGE_RE = re.compile(r"\bsignatures::(\w+)\b")


def _strip_comments(txt: str) -> str:
    txt = _BLOCK_COMMENT_RE.sub("", txt)
    return _LINE_COMMENT_RE.sub("", txt)


def find_namespace_span(txt: str, ns: str) -> Optional[Tuple[int, int]]:
    """Returns (inner_start, inner_end) character indices for `namespace <ns> { ... }`."""
    m = re.search(rf"\bnamespace\s+{re.escape(ns)}\s*\{{", txt)
    if not m:
        return None
    start = m.end()
    depth = 1
    i = start
    n = len(txt)
    in_str = False
    while i < n and depth > 0:
        ch = txt[i]
        if in_str:
            if ch == "\\" and i + 1 < n:
                i += 2
                continue
            if ch == '"':
                in_str = False
        else:
            if ch == '"':
                in_str = True
            elif ch == "/" and i + 1 < n and txt[i + 1] == "/":
                nl = txt.find("\n", i + 2)
                i = n if nl == -1 else nl
                continue
            elif ch == "/" and i + 1 < n and txt[i + 1] == "*":
                end_c = txt.find("*/", i + 2)
                i = n if end_c == -1 else end_c + 2
                continue
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return start, i
        i += 1
    return None


def parse_offsets_h(
    offsets_h: Path,
) -> Tuple[Dict[str, str], Dict[str, int], Dict[str, int], Dict[str, str]]:
    """Returns (fields, offsets, rvas, signatures) from src/utils/offsets.h."""
    txt = offsets_h.read_text(encoding="utf-8")

    def extract_ns(ns: str) -> str:
        span = find_namespace_span(txt, ns)
        return txt[span[0] : span[1]] if span else ""

    fields_map: Dict[str, str] = {}
    for m in re.finditer(
        r'inline\s+constexpr\s+const\s+char\*\s+(\w+)\s*=\s*"([^"]*)";',
        extract_ns("fields"),
    ):
        fields_map[m.group(1)] = m.group(2)

    offsets_map: Dict[str, int] = {}
    for m in re.finditer(
        r"inline\s+constexpr\s+int32_t\s+(\w+)\s*=\s*(0x[0-9A-Fa-f]+|\d+);",
        extract_ns("offsets"),
    ):
        offsets_map[m.group(1)] = int(m.group(2), 0)

    rvas_map: Dict[str, int] = {}
    for m in re.finditer(
        r"inline\s+constexpr\s+uintptr_t\s+(\w+)\s*=\s*(0x[0-9A-Fa-f]+|\d+);",
        extract_ns("RVA"),
    ):
        rvas_map[m.group(1)] = int(m.group(2), 0)

    sigs_map: Dict[str, str] = {}
    for m in re.finditer(
        r"inline\s+constexpr\s+const\s+char\*\s+(\w+)\s*=\s*((?:\"[^\"]*\"\s*)+);",
        extract_ns("signatures"),
        re.S,
    ):
        sigs_map[m.group(1)] = "".join(re.findall(r'"([^"]*)"', m.group(2))).strip()

    return fields_map, offsets_map, rvas_map, sigs_map


def _parse_enum_expr(expr: str) -> Optional[int]:
    s = expr.strip()
    if re.fullmatch(r"-?(?:0x[0-9A-Fa-f]+|\d+)", s):
        return int(s, 0)
    m = re.fullmatch(r"(\d+|0x[0-9A-Fa-f]+)\s*<<\s*(\d+)", s)
    if m:
        return int(m.group(1), 0) << int(m.group(2), 0)
    return None


def parse_cpp_enum(cpp_path: Path, enum_name: str) -> Dict[str, int]:
    if not cpp_path.is_file():
        return {}
    txt = _strip_comments(cpp_path.read_text(encoding="utf-8", errors="ignore"))
    m = re.search(
        rf"enum\s+(?:class\s+)?{re.escape(enum_name)}\b[^{{]*\{{(.*?)\}};", txt, re.S
    )
    if not m:
        return {}
    out: Dict[str, int] = {}
    next_val = 0
    for item in m.group(1).split(","):
        entry = item.strip()
        if not entry:
            continue
        if "=" in entry:
            name_part, val_part = entry.split("=", 1)
            name = name_part.strip()
            parsed = _parse_enum_expr(val_part)
            if parsed is not None and re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", name):
                out[name] = parsed
                next_val = parsed + 1
        elif re.fullmatch(r"[A-Za-z_][A-Za-z0-9_]*", entry):
            out[entry] = next_val
            next_val += 1
    return out


def diff_cpp_enum(
    cpp_vals: Dict[str, int], dump_vals: Dict[str, int]
) -> Tuple[List[Dict[str, object]], List[str], List[Tuple[str, int]]]:
    """Returns (mismatched, extra_in_cpp, new_in_dump)."""
    mismatched = [
        {"name": k, "cpp": v, "dump": dump_vals[k]}
        for k, v in cpp_vals.items()
        if k in dump_vals and dump_vals[k] != v
    ]
    extra_in_cpp = [k for k in cpp_vals if k not in dump_vals]
    new_in_dump = [(k, v) for k, v in dump_vals.items() if k not in cpp_vals]
    return mismatched, extra_in_cpp, new_in_dump


def append_enum_members(
    cpp_path: Path, enum_name: str, new_members: List[Tuple[str, int]]
) -> int:
    """Safely appends newly added enum entries before `};`. Returns count appended."""
    if not cpp_path.is_file() or not new_members:
        return 0
    txt = cpp_path.read_text(encoding="utf-8")
    m = re.search(
        rf"(enum\s+(?:class\s+)?{re.escape(enum_name)}\b[^{{]*\{{)(.*?)(\n[ \t]*\}};)",
        txt,
        re.S,
    )
    if not m:
        return 0

    body = m.group(2)
    indent_m = re.search(r"^([ \t]+)[A-Za-z_][A-Za-z0-9_]*\s*=", body, re.M)
    indent = indent_m.group(1) if indent_m else "  "

    lines = body.rstrip().splitlines()
    if lines:
        last = lines[-1]
        code_part, sep, comment_part = last.partition("//")
        code_stripped = code_part.rstrip()
        if (
            code_stripped
            and not code_stripped.endswith(",")
            and not code_stripped.endswith("{")
        ):
            ws = code_part[len(code_stripped) :]
            lines[-1] = f"{code_stripped},{ws}{sep}{comment_part}"
    body_fixed = "\n".join(lines)

    additions = "\n".join(f"{indent}{name} = {val}," for name, val in new_members)
    new_body = f"{body_fixed}\n{additions}"
    new_txt = txt[: m.start(2)] + new_body + txt[m.end(2) :]
    cpp_path.write_text(new_txt, encoding="utf-8")
    return len(new_members)


def find_used_signatures(src_dir: Path, sig_names: List[str]) -> Set[str]:
    sig_set = set(sig_names)
    used: Set[str] = set()
    for ext in ("*.cpp", "*.h", "*.hpp"):
        for path in src_dir.rglob(ext):
            if "vendor" in path.parts or path.name == "offsets.h":
                continue
            txt = _strip_comments(path.read_text(encoding="utf-8", errors="ignore"))
            for name in _SIG_USAGE_RE.findall(txt):
                if name in sig_set:
                    used.add(name)
    return used


def load_tracked_dump(dump_path: Path) -> Dict[Tuple[str, str], dump_parser.TypeEntry]:
    targets: Set[Tuple[str, str]] = set()
    for ns, cls, _, _, _ in TRACKED_METHODS.values():
        targets.add((ns, cls))
    for ns, cls, _ in TRACKED_FIELDS.values():
        targets.add((ns, cls))
    for _, _, ns, ename in TRACKED_ENUMS:
        targets.add((ns, ename))
    return dump_parser.parse_dump_targets(dump_path, targets)


def patch_offsets_h(
    offsets_h: Path,
    new_rvas: Dict[str, int],
    new_offsets: Dict[str, int],
    new_sigs: Dict[str, str],
) -> Tuple[int, int, int]:
    """Patches RVAs, field offsets, and AOB signatures in src/utils/offsets.h."""
    txt = offsets_h.read_text(encoding="utf-8")
    rva_changed = 0
    off_changed = 0
    sig_changed = 0

    def patch_ns(
        source: str,
        ns: str,
        pattern: str,
        repl_fn,
        flags: int = 0,
    ) -> str:
        span = find_namespace_span(source, ns)
        if not span:
            return source
        s, e = span
        patched = re.sub(pattern, repl_fn, source[s:e], flags=flags)
        return source[:s] + patched + source[e:]

    def repl_rva(m: re.Match) -> str:
        nonlocal rva_changed
        prefix, name, sep, old_val = m.group(1), m.group(2), m.group(3), m.group(4)
        if name in new_rvas:
            val_hex = f"0x{new_rvas[name]:X}"
            if int(old_val, 0) != new_rvas[name]:
                rva_changed += 1
                return f"{prefix}{name}{sep}{val_hex}"
        return m.group(0)

    def repl_off(m: re.Match) -> str:
        nonlocal off_changed
        prefix, name, sep, old_val = m.group(1), m.group(2), m.group(3), m.group(4)
        if name in new_offsets:
            val_hex = f"0x{new_offsets[name]:X}"
            if int(old_val, 0) != new_offsets[name]:
                off_changed += 1
                return f"{prefix}{name}{sep}{val_hex}"
        return m.group(0)

    if new_rvas:
        txt = patch_ns(
            txt,
            "RVA",
            r"(inline\s+constexpr\s+uintptr_t\s+)(\w+)(\s*=\s*)(0x[0-9A-Fa-f]+|\d+)",
            repl_rva,
        )

    if new_offsets:
        txt = patch_ns(
            txt,
            "offsets",
            r"(inline\s+constexpr\s+int32_t\s+)(\w+)(\s*=\s*)(0x[0-9A-Fa-f]+|\d+)",
            repl_off,
        )

    if new_sigs:

        def repl_sig(m: re.Match) -> str:
            nonlocal sig_changed
            prefix, name, sep, old_lit = (
                m.group(1),
                m.group(2),
                m.group(3),
                m.group(4),
            )
            if name in new_sigs:
                old_val = "".join(re.findall(r'"([^"]*)"', old_lit)).strip()
                if old_val != new_sigs[name]:
                    sig_changed += 1
                    return f'{prefix}{name}{sep}"{new_sigs[name]}";'
            return m.group(0)

        txt = patch_ns(
            txt,
            "signatures",
            r"(inline\s+constexpr\s+const\s+char\*\s+)(\w+)(\s*=\s*)((?:\"[^\"]*\"\s*)+);",
            repl_sig,
            flags=re.S,
        )

    if rva_changed or off_changed or sig_changed:
        offsets_h.write_text(txt, encoding="utf-8")
    return rva_changed, off_changed, sig_changed
