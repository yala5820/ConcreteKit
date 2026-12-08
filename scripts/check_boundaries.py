#!/usr/bin/env python3
"""Check SDK include boundaries without a compiler or target-platform sysroot."""

import argparse
from bisect import bisect_right
from collections import defaultdict
from pathlib import Path
import posixpath
import re
import sys
from typing import NamedTuple


LAYERS = {"contracts", "runtime", "api", "modules", "governance", "adapters", "examples"}
SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".c++", ".h", ".hh", ".hpp", ".hxx",
            ".h++", ".inc", ".inl", ".ipp", ".tpp", ".tcc", ".mm"}

# The portable layers may only use SDK headers and the C++17 standard library.
# An allowlist also catches previously unseen vendor SDKs and platform headers.
STANDARD_HEADERS = set("""
    algorithm any array atomic bitset cassert ccomplex cctype cerrno cfenv cfloat
    charconv chrono cinttypes ciso646 climits clocale cmath codecvt complex
    condition_variable csetjmp csignal cstdalign cstdarg cstdbool cstddef cstdint
    cstdio cstdlib cstring ctgmath ctime cuchar cwchar cwctype deque exception
    execution filesystem forward_list fstream functional future initializer_list
    iomanip ios iosfwd iostream istream iterator limits list locale map memory
    memory_resource mutex new numeric optional ostream queue random ratio regex
    scoped_allocator set shared_mutex sstream stack stdexcept streambuf string
    string_view strstream system_error thread tuple type_traits typeindex typeinfo
    unordered_map unordered_set utility valarray variant vector
    assert.h complex.h ctype.h errno.h fenv.h float.h inttypes.h iso646.h limits.h
    locale.h math.h setjmp.h signal.h stdalign.h stdarg.h stdbool.h stddef.h
    stdint.h stdio.h stdlib.h string.h tgmath.h time.h uchar.h wchar.h wctype.h
""".split())

# Keep quoted strings intact for include operands. Mask raw strings so embedded
# lines that look like directives cannot add edges to the dependency graph.
TOKENS = re.compile(
    r'//[^\n]*|/\*.*?(?:\*/|\Z)'
    r'|(?:u8|[uUL])?R"(?P<tag>[^\s()\\]{0,16})\(.*?\)(?P=tag)"'
    r'|"(?:\\.|[^"\\\n])*"|\'(?:\\.|[^\'\\\n])*\'',
    re.DOTALL,
)
DIRECTIVE = re.compile(r"^[^\S\n]*(#)[^\S\n]*include\b[^\S\n]*(.*)$", re.MULTILINE)
HEADER = re.compile(r'^(?:"[^"]+"|<[^>]+>)')


class Include(NamedTuple):
    file: str
    line: int
    spelling: str

    def report(self, rule, detail):
        return f"{self.file}:{self.line}: [{rule}] #include {self.spelling} -- {detail}"


def mask_token(match):
    token = match.group()
    if token.startswith(("//", "/*")):
        return " " * len(token)
    if match.group("tag") is not None:
        return "@" * len(token)
    return token


def includes(path, contents):
    # C++ splices backslash-newlines before recognizing comments or directives.
    fragments = []
    line_starts = []
    offset = 0
    for line in contents.splitlines(keepends=True):
        line_starts.append(offset)
        fragment = line[:-2] if line.endswith("\\\n") else line
        fragments.append(fragment)
        offset += len(fragment)

    # Masking preserves offsets, including inside a multiline comment between
    # '#' and 'include'. Report the physical line on which the directive starts.
    masked = TOKENS.sub(mask_token, "".join(fragments))
    for directive in DIRECTIVE.finditer(masked):
        line_no = bisect_right(line_starts, directive.start(1))
        operand = directive.group(2).strip()
        header = HEADER.match(operand)
        yield Include(path, line_no, header.group() if header else operand)


def owner(path):
    """Map a repository-relative or logical SDK path to its component."""
    parts = Path(path).parts
    if not parts or parts[0] not in LAYERS:
        return None
    layer = parts[0]
    if parts[1:4] == ("include", "concrete", layer):
        parts = (layer,) + parts[4:]
    if layer == "runtime" and parts[1:2] == ("pipeline",):
        return "runtime/pipeline"
    if layer == "modules" and len(parts) >= 3:
        return "/".join(parts[:2])
    return layer


def resolve_include(root, source, spelling, public_headers):
    """Return the repository path of an SDK header, or an empty path for external headers."""
    name = spelling[1:-1].replace("\\", "/")
    # Quoted includes search the including file's directory before include roots.
    if spelling.startswith('"'):
        sibling = (root / source).parent / name
        if sibling.is_file():
            try:
                return sibling.resolve().relative_to(root).as_posix()
            except ValueError:  # A header outside the SDK.
                return ""

    normalized = posixpath.normpath(name)
    if normalized in public_headers:
        return public_headers[normalized]
    if normalized.startswith("concrete/"):
        logical = normalized[len("concrete/"):]
        layer = logical.split("/")[0]
        if layer in LAYERS:
            return f"{layer}/include/{normalized}"
    if owner(normalized):
        return normalized

    # A relative cross-component reference is still a dependency when the
    # target does not exist yet (e.g. an optional backend in a platform branch).
    if spelling.startswith('"'):
        relative = posixpath.normpath(posixpath.join(posixpath.dirname(source), name))
        component = owner(relative)
        if component != owner(source):
            return relative
    return ""


def violation(source, header_path, spelling):
    target = owner(header_path)
    if source in {"contracts", "runtime", "runtime/pipeline"}:
        # A checked-in vendor copy is private even when a quoted include
        # resolves physically inside the including component.
        parts = spelling[1:-1].lower().replace("\\", "/").split("/")
        if ({"third_party", "third-party", "vendor", "boost", "curl", "nlohmann"}.intersection(parts)
                or parts[-1] in {"windows.h", "jni.h", "pthread.h", "sqlite3.h", "llama.h",
                                 "onnxruntime_cxx_api.h"}):
            return "portable-header", f"{source} cannot include a private platform or vendor header"
        if target is None:
            if spelling[1:-1] not in STANDARD_HEADERS:
                return "portable-header", f"{source} requires a C++17 standard or SDK header"
        elif source == "contracts" and target != "contracts":
            return "contracts-only", f"contracts cannot depend on {target}"
        elif source == "runtime" and target == "runtime/pipeline":
            return "runtime-no-pipeline", "runtime core must build without runtime/pipeline"
        elif (source == "runtime/pipeline" and target == "runtime"
              and not header_path.startswith("runtime/include/concrete/runtime/")):
            return "pipeline-core-interface", "pipeline may only use public runtime core headers"
        elif source.startswith("runtime") and target not in {"contracts", "runtime", source}:
            return "runtime-dependencies", f"{source} cannot depend on {target}"
    if target == "examples" and source != "examples":
        return "no-examples", f"{source} cannot depend on examples"
    if source == "api" and target and target.split("/")[0] in {"modules", "adapters"}:
        return "api-dependencies", f"api cannot depend on {target}"
    return None


def cycles(graph, rule):
    """Report a witness include and the dependency chain for each DFS back edge."""
    finished = set()
    active = []

    def visit(node):
        active.append(node)
        for target, edge in sorted(graph.get(node, {}).items()):
            if target in active:
                loop = active[active.index(target):] + [target]
                yield edge.report(rule, " -> ".join(loop))
            elif target not in finished:
                yield from visit(target)
        active.pop()
        finished.add(node)

    for node in sorted(graph):
        if node not in finished:
            yield from visit(node)


def check(root):
    sources = []
    public_headers = {}
    for layer in sorted(LAYERS):
        for path in sorted((root / layer).rglob("*")):
            extensionless_header = not path.suffix and "include" in path.parts and not path.name.startswith(".")
            if not (extensionless_header or path.suffix.lower() in SUFFIXES) or not path.is_file():
                continue
            relative = path.relative_to(root).as_posix()
            sources.append(relative)
            if "/include/concrete/" in relative:
                public_headers[relative.split("/include/", 1)[1]] = relative

    errors = []
    layers = defaultdict(dict)
    modules = defaultdict(dict)
    for source in sources:
        component = owner(source)
        layer = component.split("/")[0]
        contents = (root / source).read_text(encoding="utf-8-sig")
        for edge in includes(source, contents):
            if not HEADER.fullmatch(edge.spelling):
                errors.append(edge.report("unresolved-include", "expected a quoted or angle-bracket header"))
                continue
            header_path = resolve_include(root, source, edge.spelling, public_headers)
            problem = violation(component, header_path, edge.spelling)
            if problem:
                errors.append(edge.report(*problem))
            target = owner(header_path)
            if target:
                target_layer = target.split("/")[0]
                if layer != target_layer:
                    layers[layer].setdefault(target_layer, edge)
                elif layer == "modules" and component != target:
                    modules[component].setdefault(target, edge)
    errors.extend(cycles(layers, "layer-cycle"))
    errors.extend(cycles(modules, "module-cycle"))
    return sources, errors


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--root", type=Path, default=Path(__file__).resolve().parents[1])
    root = parser.parse_args().root.resolve()
    if not any((root / layer).is_dir() for layer in LAYERS):
        parser.error(f"no SDK source directories under {root}")
    try:
        sources, errors = check(root)
    except (OSError, UnicodeError) as error:
        parser.exit(2, f"Cannot scan SDK: {error}\n")
    for error in errors:
        print(error, file=sys.stderr)
    print(f"Checked {len(sources)} SDK files, {len(errors)} boundary violation(s).")
    return int(bool(errors))


if __name__ == "__main__":
    sys.exit(main())
