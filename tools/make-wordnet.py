#!/usr/bin/env python3
"""Make the bundled WordNet dictionary (DSL) from Open English WordNet.

    tools/make-wordnet.py DIR OUTPUT.dsl.dz LICENSE.txt

DIR holds the files of an "english-wordnet-YYYY.zip" release (data.noun,
index.noun, noun.exc, ...) from https://github.com/globalwordnet/english-wordnet.
Its name, such as "oewn2026", gives the edition.
Needs nothing but Python. The same input always gives the same output.
"""

import gzip
import re
import sys
from pathlib import Path

PARTS = [("noun", "n"), ("verb", "v"), ("adj", "a"), ("adv", "r")]
PART_NAMES = {"noun": "noun", "verb": "verb", "adj": "adjective", "adv": "adverb"}

# Pointer symbols of the data files, in the order in which they are listed
RELATIONS = [
    ("Antonyms", ("!",), 0),
    ("Similar", ("&",), 0),
    ("See also", ("^",), 0),
    ("Kind of", ("@", "@i"), 0),
    ("Kinds", ("~", "~i"), 16),
    ("Part of", ("#p", "#m", "#s"), 0),
    ("Parts", ("%p", "%m", "%s"), 16),
    ("Related forms", ("+",), 0),
    ("Topic", (";c", ";r", ";u"), 0),
]

EXAMPLES = re.compile(r';\s*(?="[^"]*"(?:\s*-\s*[^;"]+)?\s*(?:;|$))')


CREDIT = """\
Open English WordNet, https://en-word.net/
Copyright (c) 2019-present, the Open English WordNet team
Licence: Creative Commons Attribution 4.0 International (CC BY 4.0),
https://creativecommons.org/licenses/by/4.0/

It is derived from Princeton WordNet, https://wordnet.princeton.edu/, under the
WordNet License. Diction converted the data to the DSL dictionary format with
tools/make-wordnet.py; the definitions are unchanged.

The notice in the data files:

"""


def escape(text):
    return re.sub(r"([\\\[\]{}~@<>#^])", r"\\\1", text)


def escape_headword(text):
    return re.sub(r"([\\\[\]{}~@<>#^()])", r"\\\1", text)


def plain(lemma):
    """The word of a data file: no underscores, no marker such as "(a)"."""
    return re.sub(r"\((?:a|p|ip)\)$", "", lemma).replace("_", " ")


def read_synsets(path):
    synsets = {}
    for line in path.open(encoding="utf-8"):
        if line.startswith("  ") or not line.strip():
            continue  # the licence
        fields, _, gloss = line.partition(" | ")
        fields = fields.split()
        count = int(fields[3], 16)
        words = [plain(word) for word in fields[4:4 + 2 * count:2]]
        at = 4 + 2 * count
        pointers = []
        for i in range(int(fields[at])):
            symbol, offset, part, numbers = fields[at + 1 + 4 * i:at + 5 + 4 * i]
            pointers.append((symbol, "a" if part == "s" else part, offset,
                             int(numbers[:2], 16), int(numbers[2:], 16)))
        definition, *examples = EXAMPLES.split(gloss.strip().replace('\\"', "'"))
        synsets[fields[0]] = (words, pointers, definition.strip(" ;"),
                              [e.strip(" ;") for e in examples])
    return synsets


def read_index(path):
    index = {}
    for line in path.open(encoding="utf-8"):
        if line.startswith("  ") or not line.strip():
            continue
        fields = line.split()
        index[fields[0]] = fields[-int(fields[2]):]
    return index


def links(words):
    return ", ".join(f"<<{escape(word)}>>" for word in words)


def write_sense(out, number, total, key, synset, synsets):
    words, pointers, definition, examples = synset
    prefix = f"[b]{number}.[/b] " if total > 1 else ""
    out.append(f"\t[m2]{prefix}[trn]{escape(definition)}[/trn][/m]")
    for example in examples:
        out.append(f"\t[m3][*][ex]{escape(example)}[/ex][/*][/m]")

    same = [word for word in words if word.lower() != key]
    if same:
        out.append(f"\t[m3][com][p]Synonyms[/p]: {links(same)}[/com][/m]")

    own = [i + 1 for i, word in enumerate(words) if word.lower() == key]
    for label, symbols, limit in RELATIONS:
        found = []
        for symbol, part, offset, source, target in pointers:
            if symbol not in symbols or (source and source not in own):
                continue
            other = synsets[part].get(offset)
            if not other:
                continue
            for word in [other[0][target - 1]] if target else other[0]:
                if word not in found and word.lower() != key:
                    found.append(word)
        if found:
            more = ", …" if limit and len(found) > limit else ""
            out.append(f"\t[m3][com][p]{label}[/p]: {links(found[:limit or None])}{more}[/com][/m]")


def main():
    if len(sys.argv) != 4:
        sys.exit(__doc__)
    source, target, licence = map(Path, sys.argv[1:])

    synsets = {short: read_synsets(source / f"data.{name}") for name, short in PARTS}
    indexes = {name: read_index(source / f"index.{name}") for name, _ in PARTS}

    # "went" also leads to "go", unless it is a word of its own
    lemmas = set().union(*indexes.values())
    forms = {}
    for name, _ in PARTS:
        for line in (source / f"{name}.exc").open(encoding="utf-8"):
            form, *bases = line.split()
            for base in bases:
                if form not in lemmas and base in lemmas:
                    forms.setdefault(base, [])
                    if form not in forms[base]:
                        forms[base].append(form)
                    break

    year = re.search(r"20\d\d$", source.resolve().name)
    out = [f'#NAME "Open English WordNet{" " + year.group(0) if year else ""}"',
           '#INDEX_LANGUAGE "English"', '#CONTENTS_LANGUAGE "English"', ""]

    for lemma in sorted(lemmas):
        key = plain(lemma).lower()
        spellings = {}
        for name, short in PARTS:
            for offset in indexes[name].get(lemma, []):
                for word in synsets[short][offset][0]:
                    if word.lower() == key:
                        spellings[word] = spellings.get(word, 0) + 1
        if not spellings:
            sys.exit(f"{lemma}: not in its synsets")
        # Lookups ignore case, so one spelling is enough: "march", not "March"
        headword = key if key in spellings else max(sorted(spellings), key=spellings.get)

        out.append(escape_headword(headword))
        out.extend(escape_headword(plain(form)) for form in forms.get(lemma, []))
        for name, short in PARTS:
            offsets = indexes[name].get(lemma)
            if not offsets:
                continue
            out.append(f"\t[m1][b][c]{PART_NAMES[name]}[/c][/b][/m]")
            for number, offset in enumerate(offsets, 1):
                write_sense(out, number, len(offsets), key, synsets[short][offset], synsets)

    data = ("\ufeff" + "\n".join(out) + "\n").encode("utf-8")
    with target.open("wb") as raw, gzip.GzipFile("", "wb", 9, raw, mtime=0) as packed:
        packed.write(data)

    # The licence is at the top of each data file, with numbered lines
    text = []
    for line in (source / "data.noun").open(encoding="utf-8"):
        if not line.startswith("  "):
            break
        text.append(re.sub(r"^ +\d+ ?", "", line).rstrip())
    licence.write_text(CREDIT + "\n".join(text) + "\n", encoding="utf-8")
    print(f"{target}: {len(lemmas)} words, {target.stat().st_size / 1e6:.1f} MB")


main()
