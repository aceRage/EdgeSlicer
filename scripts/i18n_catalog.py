#!/usr/bin/env python3
"""The translation template and the list of source files it is made from.

    python scripts/i18n_catalog.py check     nothing is written; exit code 1 if a source file with translatable texts
                                             is missing from list.txt (CI and ctest run this)
    python scripts/i18n_catalog.py update    bring list.txt, Snapmaker_Orca.pot and every .po file up to date
                                             (what "run_gettext --full" runs)

localization/i18n/list.txt names the sources xgettext reads, localization/i18n/list_excluded.txt the ones left out on
purpose, each with its reason. A source file that has a text in L(), _L(), _u8L(), ... has to be in one of the two.

"update" never loses a translation: a text that is gone from the sources stays in the .po files as an obsolete (#~)
entry, and a new text starts empty (English is shown), never with a guess from a similar text.

Needs Python 3.8 and GNU gettext: tools/*.exe on Windows, the ones on the PATH elsewhere.
"""

import argparse
import configparser
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
I18N = REPO / "localization" / "i18n"
LIST = I18N / "list.txt"
EXCLUDED = I18N / "list_excluded.txt"
POT = I18N / "Snapmaker_Orca.pot"
HINTS = REPO / "resources" / "data" / "hints.ini"

# The macros and functions whose literal argument is a source text, as xgettext wants them: the plain name, or the
# numbers of the arguments that are the text, the plural (1,2) and the context (2c). The one place that has them.
KEYWORDS = {
    "L": "",
    "_L": "",
    "_u8L": "",
    "_": "",
    "_utf8": "",
    "tr_u8": "",  # Plater.cpp's wrapper of _L()
    "wxGetTranslation": "",
    "L_CONTEXT": "1,2c",
    "_L_CONTEXT": "1,2c",
    "_u8L_CONTEXT": "1,2c",
    "_CTX": "1,2c",
    "_CTX_utf8": "1,2c",
    "_L_PLURAL": "1,2",
}
SOURCE_SUFFIXES = {".c", ".cc", ".cpp", ".cxx", ".h", ".hpp", ".mm"}

# Enough C++ to tell a call from a comment and a string.
TOKEN = re.compile(
    r"""(?P<skip>//(?:[^\n\\]|\\.)*|/\*.*?\*/|\s+)
      | (?P<raw>(?:u8|[uUL])?R"(?P<delim>[^()\\\s]{0,16})\(.*?\)(?P=delim)")
      | (?P<string>(?:u8|[uUL])?"(?:[^"\\\n]|\\.)*")
      | (?P<char>'(?:[^'\\\n]|\\.)+')
      | (?P<name>[A-Za-z_]\w*)
      | (?P<number>\d(?:'?[\w.])*)
      | (?P<other>.)""",
    re.VERBOSE | re.DOTALL,
)


def has_texts(source: str) -> bool:
    """Whether the source calls one of KEYWORDS with a string literal, comments and macro definitions aside."""
    name, state, define = "", 0, False  # state: 1 after a keyword, 2 after its "("
    for token in TOKEN.finditer(source):
        kind = token.lastgroup
        if kind == "delim":
            kind = "raw"
        if kind == "skip":
            continue
        text = token.group()
        if state == 2 and kind in ("string", "raw") and text.strip("u8UL") != '""':
            return True
        if kind == "name":
            state = 1 if text in KEYWORDS and not define else 0
            define = text == "define"
        elif state == 1 and text == "(":
            state = 2
        elif not (state == 2 and text == "("):
            state = 0
            define = False
    return False


def source_files():
    """Every C++ source under src/, as list.txt spells it."""
    for folder, folders, names in os.walk(REPO / "src"):
        folders.sort()
        for name in sorted(names):
            if os.path.splitext(name)[1] in SOURCE_SUFFIXES:
                yield (Path(folder) / name).relative_to(REPO).as_posix()


def read_list():
    return [line.strip() for line in LIST.read_text(encoding="utf-8").splitlines() if line.strip()]


def read_excluded():
    """path -> reason. A path that ends in "/" is a folder with everything in it."""
    excluded = {}
    for line in EXCLUDED.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        path, _, reason = line.partition(" # ")
        if not reason.strip():
            sys.exit(f"list_excluded.txt: no reason given for {path}")
        excluded[path.strip()] = reason.strip()
    return excluded


def compare_list():
    """(files with texts that are in neither list, entries of list.txt that have to go with the reason)"""
    listed, excluded = read_list(), read_excluded()

    def is_excluded(path):
        return any(path == e or (e.endswith("/") and path.startswith(e)) for e in excluded)

    missing = []
    for path in source_files():
        if path in listed or is_excluded(path):
            continue
        if has_texts((REPO / path).read_text(encoding="utf-8", errors="replace")):
            missing.append(path)
    wrong = []
    for index, path in enumerate(listed):
        if path in listed[:index]:
            wrong.append((path, "listed twice"))
        elif is_excluded(path):
            wrong.append((path, "also in list_excluded.txt"))
        elif not (REPO / path).is_file():
            wrong.append((path, "no such file"))
    return missing, wrong


def check() -> int:
    missing, wrong = compare_list()
    for path in missing:
        print(f"{path}: has translatable texts but is not in localization/i18n/list.txt")
    for path, reason in wrong:
        print(f"localization/i18n/list.txt: {path}: {reason}")
    if missing or wrong:
        print("Run scripts/run_gettext --full (or scripts/i18n_catalog.py update), or name a file whose texts nobody "
              "sees in localization/i18n/list_excluded.txt with the reason.")
        return 1
    print("localization/i18n/list.txt covers every source file with translatable texts")
    return 0


def line_end(path: Path) -> bytes:
    """The line ends a file has now, so that a rewrite keeps them."""
    return b"\r\n" if path.is_file() and b"\r\n" in path.read_bytes() else b"\n"


def write_lines(path: Path, text: str, eol: bytes):
    path.write_bytes(text.replace("\r\n", "\n").encode("utf-8").replace(b"\n", eol))


def tool(name: str) -> str:
    bundled = REPO / "tools" / f"{name}.exe"
    if os.name == "nt" and bundled.is_file():
        return str(bundled)
    found = shutil.which(name)
    if not found:
        sys.exit(f"{name} not found: install GNU gettext")
    return found


def run(*command):
    result = subprocess.run([str(c) for c in command], cwd=REPO, capture_output=True, text=True, encoding="utf-8",
                            errors="replace")
    if result.returncode != 0:
        sys.exit(f"{command[0]} failed:\n{result.stdout}{result.stderr}")


def quoted(text: str) -> str:
    return '"' + text.replace("\\", "\\\\").replace('"', '\\"').replace("\n", "\\n").replace("\t", "\\t") + '"'


def unescaped(text: str) -> str:
    """What HintNotification.cpp makes of a value of hints.ini (unescape_string_cstyle)"""
    return re.sub(r"\\(.)", lambda m: {"n": "\n", "r": "\r", "t": "\t"}.get(m.group(1), m.group(1)), text)


def hints_catalog() -> str:
    """The texts of resources/data/hints.ini as a template. They are no C++, so xgettext cannot read them."""
    config = configparser.ConfigParser(interpolation=None)
    config.read_string(HINTS.read_text(encoding="utf-8"))
    out = ['msgid ""\nmsgstr ""\n"Content-Type: text/plain; charset=UTF-8\\n"\n"Content-Transfer-Encoding: 8bit\\n"\n']
    seen = set()
    for section in config.sections():
        text = unescaped(config[section].get("text", ""))
        if text and text not in seen:
            seen.add(text)
            out.append(f"#. {section}\nmsgid {quoted(text)}\nmsgstr \"\"\n")
    return "\n".join(out)


C_FORMAT = re.compile(r"%(\d+\$)?[-+#0]*(\d+|\*)?(\.(\d+|\*)?)?(hh|h|ll|l|j|z|t|L)?[diouxXeEfFgGaAcspn%]")
BOOST_FORMAT = re.compile(r"%\d+%|%\d+\$|%\|")


def without_false_formats(pot: str) -> str:
    """xgettext takes the "% o" of "50% of the skin depth" for a placeholder. msgmerge would then hide every translation
    that has no such "placeholder", so a format flag stays only where the text has a real one."""

    def tidy(match):
        text = "".join(re.findall(r'^(?:msgid |msgid_plural )?"(.*)"$', match.group(2), re.MULTILINE))
        flags = [f for f in match.group(1)[2:].split(", ") if f.strip() and
                 not (f.strip() == "possible-c-format" and not C_FORMAT.search(text)) and
                 not (f.strip() == "possible-boost-format" and not BOOST_FORMAT.search(text))]
        return ("#, " + ", ".join(f.strip() for f in flags) + "\n" if flags else "") + match.group(2)

    return re.sub(r"^(#,.*)\n((?:(?!msgstr).*\n)+)", tidy, pot.replace("\r\n", "\n"), flags=re.MULTILINE)


def without_date(pot: str) -> str:
    return re.sub(r'"POT-Creation-Date: [^\n]*\n', "", pot.replace("\r\n", "\n"))


def update() -> int:
    # 1. list.txt: the order stays, new files go to the end.
    missing, wrong = compare_list()
    bad = {path for path, _ in wrong}
    kept, eol = [], line_end(LIST)
    for path in read_list():
        if path not in kept and (path not in bad or dict(wrong)[path] == "listed twice"):
            kept.append(path)
    if missing or wrong:
        write_lines(LIST, "\n".join(kept + missing) + "\n", eol)
        print(f"list.txt: {len(missing)} file(s) added, {len(wrong)} entries removed")

    # 2. The template, from the sources and hints.ini.
    with tempfile.TemporaryDirectory(prefix="i18n_") as folder:
        folder = Path(folder)
        files, hints, pot = folder / "files.txt", folder / "hints.pot", folder / "all.pot"
        write_lines(files, "\n".join(kept + missing) + "\n", b"\n")
        run(tool("xgettext"), "--language=C++", "--keyword",
            *(f"--keyword={name}{':' + args if args else ''}" for name, args in KEYWORDS.items()),
            "--add-comments=TRN", "--from-code=UTF-8", "--no-location", "--debug", "--boost",
            "--package-name=EdgeSlicer", "-f", files, "-o", pot)
        write_lines(hints, hints_catalog(), b"\n")
        run(tool("xgettext"), "--language=PO", "--join-existing", "--no-location", "--debug", "--add-comments", hints, "-o", pot)
        new = without_false_formats(pot.read_text(encoding="utf-8"))

    old = POT.read_text(encoding="utf-8") if POT.is_file() else ""
    if without_date(old) != without_date(new):
        write_lines(POT, new, line_end(POT))
        print("Snapmaker_Orca.pot: written")
    else:
        print("Snapmaker_Orca.pot: no change")

    # 3. Every language. -N: no guesses from similar texts.
    for po in sorted(I18N.glob("*/Snapmaker_Orca_*.po")):
        eol = line_end(po)
        run(tool("msgmerge"), "--quiet", "--no-fuzzy-matching", "--no-location", "-o", po, po, POT)
        write_lines(po, po.read_text(encoding="utf-8"), eol)
    print("The .po files are merged with the template")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=("check", "update"))
    return check() if parser.parse_args().command == "check" else update()


if __name__ == "__main__":
    sys.exit(main())
