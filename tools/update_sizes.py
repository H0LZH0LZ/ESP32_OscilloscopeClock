#!/usr/bin/env python3
"""
update_sizes.py – trägt Programmgröße und Arbeitsspeicher der Firmware in README und Doku ein.

Liest aus der Ausgabe von arduino-cli compile (Standard-Partitionsschema):
    Sketch uses 1252658 bytes (95%) of program storage space. Maximum is 1310720 bytes.
    Global variables use 75764 bytes (23%) of dynamic memory, ...
und ersetzt die bisher eingetragenen Werte (gemerkt in tools/build_sizes.json) in
README.md, README.en.md, docs/dokumentation.html und docs/documentation.en.html – deutsch
mit Punkt (1.252.658), englisch mit Komma (1,252,658). Die Prozentangaben hinter einer Zahl
(bis zur nächsten schließenden Klammer) werden mitgeführt: Standard-Schema, „Huge APP“
(3 MB, erkennbar an 3.145.728 bzw. „Huge“) und Arbeitsspeicher.

Aufruf:  python3 tools/update_sizes.py compile.log
         python3 tools/update_sizes.py --check      (nur prüfen, ob alle Stellen zum Stand passen)
"""
import json
import os
import re
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
STATE = os.path.join(ROOT, 'tools', 'build_sizes.json')
FILES = ['README.md', 'README.en.md', 'docs/dokumentation.html', 'docs/documentation.en.html']
HUGE_MAX = 3145728


def fmt(n, sep):
    return f'{n:,}'.replace(',', sep)


def pct(n, m):
    return n * 100 // m          # abgerundet wie die Arduino-Ausgabe


def forms(n):
    return [fmt(n, '.'), fmt(n, ',')]


def update(text, old, new, pcts):
    """Ersetzt old durch new (beide Schreibweisen) und die Prozente bis zur nächsten ')'."""
    out, pos = [], 0
    pat = re.compile('|'.join(re.escape(f) for f in forms(old)))
    for m in pat.finditer(text):
        out.append(text[pos:m.start()])
        sep = '.' if '.' in m.group(0) else ','
        out.append(fmt(new, sep))
        end = text.find(')', m.end())
        end = len(text) if end < 0 else end + 1
        win = text[m.end():end]

        def repl(p):
            before, after = win[:p.start()], win[p.end():p.end() + 20]
            huge = fmt(HUGE_MAX, '.') in before or fmt(HUGE_MAX, ',') in before or 'Huge' in after
            return f'{pcts["huge" if huge else "main"]}{p.group(2)}%'
        out.append(re.sub(r'(?<![\d.,])(\d{1,3})(\s?)%', repl, win))
        pos = end
    out.append(text[pos:])
    return ''.join(out)


def main():
    state = json.load(open(STATE))
    if sys.argv[1:] == ['--check']:
        bad = 0
        for f in FILES:
            s = open(os.path.join(ROOT, f), encoding='utf-8').read()
            if not any(x in s for x in forms(state['flash'])):
                print(f'{f}: Programmgröße {state["flash"]} nicht gefunden'); bad += 1
        sys.exit(1 if bad else 0)
    log = open(sys.argv[1]).read()
    m1 = re.search(r'Sketch uses (\d+) bytes .*?Maximum is (\d+) bytes', log)
    m2 = re.search(r'Global variables use (\d+) bytes .*?Maximum is (\d+) bytes', log)
    if not (m1 and m2):
        sys.exit('update_sizes.py: Größen nicht in der Ausgabe gefunden')
    flash, fmax, ram, rmax = int(m1.group(1)), int(m1.group(2)), int(m2.group(1)), int(m2.group(2))
    for f in FILES:
        p = os.path.join(ROOT, f)
        s = open(p, encoding='utf-8').read()
        t = update(s, state['flash'], flash, {'main': pct(flash, fmax), 'huge': pct(flash, HUGE_MAX)})
        t = update(t, state['ram'], ram, {'main': pct(ram, rmax), 'huge': pct(ram, rmax)})
        if t != s:
            open(p, 'w', encoding='utf-8').write(t)
            print(f'{f}: aktualisiert')
    state.update(flash=flash, ram=ram)
    with open(STATE, 'w') as fh:
        json.dump(state, fh, indent=2)
        fh.write('\n')
    print(f'Programm {flash} Byte ({pct(flash, fmax)} % / {pct(flash, HUGE_MAX)} % Huge APP), RAM {ram} Byte ({pct(ram, rmax)} %)')


if __name__ == '__main__':
    main()
