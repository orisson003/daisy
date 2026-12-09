#!/usr/bin/env python3
"""malscan.py <file or folder> [--json] | --selftest: known malware in what DAISY is about to convert.

Every program, library and jar below the path (found by name or by its first bytes, not its data files) is scanned
with YARA-X (yr, BSD-3) against open malware rules: ReversingLabs' (MIT; ransomware, backdoors, trojans, viruses,
info-stealers, rootkits, abused signing certificates; the "potentially unwanted" set is left out) plus DAISY's own
EICAR test rule, compiled into one file for this yr. docs/SECURITY.md says why.

Exit 0: nothing matched. 1: matches (each file and rule printed; --json for the app). 3: the scan could not run
(no yr or no rules): never reported as clean.
Paths: $DAISY_YR / $DAISY_RULES, else the kit's (Resources/bin/yr, Resources/kit/rules/daisy.yarc).
"""
import json, os, shutil, subprocess, sys, tempfile

TOOLS = os.path.dirname(os.path.abspath(__file__))
CODE_EXT = ('.exe', '.dll', '.sys', '.scr', '.cpl', '.ocx', '.drv', '.com', '.so', '.jar', '.msi', '.dylib', '.ax', '.efi')
MAGIC = (b'MZ', b'\x7fELF', b'PK\x03\x04', b'\xcf\xfa\xed\xfe', b'\xca\xfe\xba\xbe', b'#!')
MAX = 512 << 20


def tools():
    yr = os.environ.get('DAISY_YR') or next((p for p in (os.path.join(TOOLS, '..', '..', 'bin', 'yr'), shutil.which('yr') or '') if p and os.path.isfile(p)), '')
    rules = os.environ.get('DAISY_RULES') or os.path.join(TOOLS, '..', 'rules', 'daisy.yarc')
    return (yr if yr and os.access(yr, os.X_OK) else ''), (rules if os.path.isfile(rules) else '')


def code_files(path):
    """the files that are code: by extension, or by their first bytes (a Linux program has no extension)"""
    if os.path.isfile(path): yield path; return
    n = 0
    for top, dirs, files in os.walk(path):
        for f in files:
            p = os.path.join(top, f)
            if os.path.islink(p) or not os.path.isfile(p): continue
            try:
                if os.path.getsize(p) > MAX: continue
                if not f.lower().endswith(CODE_EXT):
                    with open(p, 'rb') as h:
                        if not h.read(4).startswith(MAGIC): continue
            except OSError: continue
            yield p; n += 1
            if n >= 50000: return


def meta_of(rule):
    """a matched rule's metadata as a dict, whatever shape yr prints it in: a dict, [key, value] pairs, or objects with
    an identifier (or key, name) and a value (some yr releases print these)"""
    meta = rule.get('meta') or rule.get('metadata') or []
    def val(v): return v.get('value', v.get('string', v)) if isinstance(v, dict) else v   # a typed value: {"type": ..., "value": ...}
    if isinstance(meta, dict): return {k: val(v) for k, v in meta.items() if isinstance(k, str)}
    m = {}
    for x in meta:
        if isinstance(x, (list, tuple)) and len(x) == 2 and isinstance(x[0], str): m[x[0]] = val(x[1])
        elif isinstance(x, dict):
            k = x.get('identifier', x.get('key', x.get('name')))
            if isinstance(k, str): m[k] = val(x.get('value'))
    return m


def about(rule):
    """what a matched rule says it finds, for the person deciding (ReversingLabs' meta: tc_detection_name, malware,
    tc_detection_type, category, description; read from the rule files): the family, its kind, its description"""
    m = meta_of(rule)
    # what the user is shown as found, in plain words: the rule's detection name (ReversingLabs' tc_detection_name, or
    # malware), else its own description, else its name (a rule compiled with a description only gave "DAISY TEST EICAR")
    fam = str(m.get('tc_detection_name') or m.get('malware') or m.get('description') or str(rule.get('identifier', '')).replace('_', ' '))
    kind = str(m.get('tc_detection_type') or m.get('category') or '').lower()
    r = dict(rule=rule.get('identifier'), family=fam, kind=kind, category=str(m.get('category', '')).lower(),
             description=str(m.get('description', '')))
    if not m: r['raw'] = json.dumps(rule)[:400]   # no metadata read: what yr printed, so the shape can be seen
    return r


def scan(path):
    """{'status': 'clean'|'found'|'unknown', 'matches': [{file, rules}], 'files': n, 'why': ...}"""
    yr, rules = tools()
    if not yr or not rules: return dict(status='unknown', matches=[], files=0, why=f'no {"yr" if not yr else "rules"} in the kit')
    t = tempfile.mkdtemp(prefix='daisy-scan.'); back = {}
    try:
        for k, p in enumerate(code_files(path)):
            ln = os.path.join(t, f'{k}_{os.path.basename(p)}'); os.symlink(os.path.abspath(p), ln); back[ln] = p
        if not back: return dict(status='clean', matches=[], files=0)
        r = subprocess.run([yr, 'scan', '-C', rules, t, '-r', '--output-format', 'ndjson', '-w', '-m'], capture_output=True, text=True)
        out = []
        for line in r.stdout.splitlines():
            try: j = json.loads(line)
            except ValueError: continue
            if j.get('rules'):
                out.append(dict(file=os.path.relpath(back.get(j.get('path'), j.get('path', '')), path if os.path.isdir(path) else os.path.dirname(path)),
                                rules=[x.get('identifier') for x in j['rules']], about=[about(x) for x in j['rules']]))
        if r.returncode and not out: return dict(status='unknown', matches=[], files=len(back), why=(r.stderr or '').strip()[-300:])
        return dict(status='found' if out else 'clean', matches=out, files=len(back))
    finally: shutil.rmtree(t, ignore_errors=True)


def selftest():
    T = tempfile.mkdtemp(prefix='malscan-selftest.'); ok = True
    def arm(name, good, got):
        nonlocal ok; print(('ok    ' if good else 'FAIL  ') + name + ('' if good else f'   [{got}]')); ok &= bool(good)
    try:
        g = os.path.join(T, 'Game'); os.makedirs(os.path.join(g, 'bin'))
        open(os.path.join(g, 'bin', 'game.exe'), 'wb').write(b'MZ' + b'\0' * 200)
        open(os.path.join(g, 'data.pak'), 'wb').write(b'X5O!P%@AP[4\\PZX54(P^)7CC)7}$EICAR-STANDARD-ANTIVIRUS-TEST-FILE!$H+H*')
        r = scan(g)
        arm('a game with no known malware is clean (and data files are not scanned)', r['status'] == 'clean' and r['files'] == 1, r)
        open(os.path.join(g, 'bin', 'helper.dll'), 'wb').write(b'MZ\0\0' + b'X5O!P%@AP[4\\PZX54(P^)7CC)7}$EICAR-STANDARD-ANTIVIRUS-TEST-FILE!$H+H*')
        r = scan(g)
        arm('the EICAR test string in a library is found, by file and rule, with what the rule says it finds',
            r['status'] == 'found' and len(r['matches']) == 1 and r['matches'][0]['file'] == 'bin/helper.dll' and r['matches'][0]['rules'] == ['DAISY_TEST_EICAR']
            and 'EICAR' in r['matches'][0]['about'][0]['family'] and not r['matches'][0]['about'][0]['family'].startswith('DAISY TEST'), r)
        shapes = [{'meta': [['malware', 'EICAR test file']]}, {'meta': {'malware': 'EICAR test file'}}, {'meta': [{'identifier': 'malware', 'value': 'EICAR test file'}]},
                  {'metadata': [['malware', 'EICAR test file']]}, {'meta': [['malware', {'type': 'string', 'value': 'EICAR test file'}]]}]
        arm('the metadata of a rule is read in each shape yr prints it (pairs, a dict, objects)', all(about(x)['family'] == 'EICAR test file' for x in shapes), [about(x) for x in shapes])
        os.environ['DAISY_RULES'] = os.path.join(T, 'none.yarc'); r = scan(g); del os.environ['DAISY_RULES']
        arm('no rules: the scan says unknown, never clean', r['status'] == 'unknown', r)
    finally: shutil.rmtree(T, ignore_errors=True)
    print('malscan selftest: ' + ('all passed' if ok else 'FAILED')); return 0 if ok else 1


if __name__ == '__main__':
    a = sys.argv[1:]
    if a[:1] == ['--selftest']: sys.exit(selftest())
    if not a: sys.exit(__doc__.splitlines()[0])
    r = scan(a[0])
    if '--json' in a: print(json.dumps(r))
    else:
        for m in r['matches']: print(f"malscan: {m['file']}: {', '.join(m['rules'])}")
        print(f"malscan: {r['status']} ({r['files']} files scanned){': ' + r['why'] if r.get('why') else ''}")
    sys.exit({'clean': 0, 'found': 1}.get(r['status'], 3))
