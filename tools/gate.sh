#!/bin/sh
# SPDX-FileCopyrightText: 2026 RasifoX
# SPDX-License-Identifier: EUPL-1.2
# Pre-merge gate (docs/CODING-STYLE.md). Run from the source root:
#   tools/gate.sh              check the tree against tools/gate-baseline.txt
#   tools/gate.sh --baseline   write the current exceptions as the new baseline
# Fails (exit 1) on anything new that is not in the baseline:
#   extern  an extern declaration in a kernel .c file (put it in a header)
#   fn      a function over 120 lines, or a listed one that grew
#   mode    a device node registered world-writable (mode & 0002)
#   names   "agent", "ajan" or "AI" in kernel code (principle 1: neutral names)
#   test    a userspace/test_*.c that no script under tests/ runs
#   dup     a check name tests/ranix_test.sh runs twice: twice at top level, or at top level and
#           inside a block (alternatives inside if/else branches are fine). Allowed repeats, by a
#           human decision only: tools/gate-dup-allowed.txt
#   binary  a built ELF binary in the source tree (outside build/): make may run it instead of
#           rebuilding from the newer source, and git never sees it
#   lang    a Turkish letter anywhere in the tree outside test data (tests/ntfs): English only
#   secret  an API key, token, private key, clear password, private path, home network address
#           or private e-mail anywhere in the tree: nothing private is published
#   merge   a merge conflict marker left in a file (a line opening with seven < or > and a space)
#   stray   a patch or editor leftover (*.orig, *.rej, *.bak, *~, *.swp, .#*): a copy of a source
#           that nobody builds or reads goes stale and gets published
#   syntax  a Python or shell script that does not parse: a boot test that dies on its first line
#           reads as one nobody ran
#   init    the kernel CFLAGS lost -ftrivial-auto-var-init=zero, or kernel code opts a variable
#           out of it (__attribute__((uninitialized))): stack bytes could reach user space
#   overwrite with GATE_BASE=<tree before the change>: a userspace/test_*.c that exists in both trees
#           but lost more than 80% of its lines (another test written over it)
# The baseline only shrinks: when you fix an exception, run --baseline and commit it.
cd "$(dirname "$0")/.." || exit 2
exec python3 -I - "$@" <<'PY'
import os, re, sys
BASELINE = 'tools/gate-baseline.txt'
CODE = ('kernel', 'drivers', 'arch', 'include')
VENDORED = ('acpica', 'linuxkpi', 'doomgeneric')    # vendored code keeps its own style
MAXF = 120

def files(exts, roots=CODE):
    for r in roots:
        for dp, dn, fn in os.walk(r):
            dn.sort()
            for f in sorted(fn):
                p = os.path.join(dp, f)
                if f.endswith(exts) and not any(d in p for d in VENDORED): yield p

def code_lines(p):
    """(line number, text) with comments blanked, strings kept."""
    out, inc = [], False
    for i, l in enumerate(open(p, errors='replace'), 1):
        s, j, res = l.rstrip('\n'), 0, ''
        if (not inc and '/' not in s) or (inc and '*/' not in s):    # most lines: no comment opens or ends
            out.append((i, '' if inc else s)); continue
        while j < len(s):
            if inc:
                k = s.find('*/', j)
                if k < 0: j = len(s); break
                inc, j = False, k + 2
            elif s.startswith('/*', j): inc, j = True, j + 2
            elif s.startswith('//', j): break
            elif s[j] == '"':
                k = j + 1
                while k < len(s) and s[k] != '"': k += 2 if s[k] == '\\' else 1
                res += s[j:k + 1]; j = k + 1
            else:
                k = j + 1
                while k < len(s) and s[k] not in '/"': k += 1
                res += s[j:k]; j = k
        out.append((i, res))
    return out

found = set()
# init: every kernel stack variable starts zeroed (Makefile AUTOINIT), so a copy
# of one to user space carries no old stack bytes; no variable opts out
init_bad = []
mk = open('Makefile').read()
if not re.search(r'^AUTOINIT :=.*-ftrivial-auto-var-init=zero', mk, re.M) or not re.search(r'^CFLAGS = .*\$\(AUTOINIT\)', mk, re.M):
    init_bad.append('init\tMakefile   (kernel CFLAGS must keep $(AUTOINIT) = -ftrivial-auto-var-init=zero)')
for p in files(('.c', '.h')):
    for i, l in code_lines(p):
        if re.search(r'__attribute__\s*\(\(\s*uninitialized', l): found.add(('init', p))
# extern in .c
for p in files(('.c',)):
    if p.startswith('include'): continue
    for i, l in code_lines(p):
        if re.search(r'\bextern\b', l): found.add(('extern', p, ' '.join(l.split())))
# long functions: a body opens with "{" at column 0 (or a column-0 signature ending in "{")
for p in files(('.c',)):
    if p.startswith('include'): continue
    L = open(p, errors='replace').read().split('\n'); name, start, sig = None, None, ''
    for i, l in enumerate(L):
        if start is None:
            if re.match(r'^[A-Za-z_]', l) and not re.match(r'^(typedef|struct\s+\w+\s*\{|enum|union)', l): sig = l
            elif not l.startswith(('\t', ' ', '{')) and l.strip() and not l.startswith('#'): sig = ''
            elif l.startswith((' ', '\t')) and sig: sig += ' ' + l.strip()
            opens = l.startswith('{') or (re.match(r'^[A-Za-z_]', l) and l.rstrip().endswith('{') and '(' in l and '=' not in l)
            m = re.search(r'(\w+)\s*\(', sig) if opens else None
            if m: name, start = m.group(1), i
        elif l.startswith('}'):
            n = i - start + 1
            if n > MAXF: found.add(('fn', p, name, n))
            name, start, sig = None, None, ''
# world-writable device nodes
for p in files(('.c',)):
    txt = '\n'.join(l for _, l in code_lines(p))
    for m in re.finditer(r'devfs_register_device\w*\s*\(([^;]*?)\)\s*;', txt, re.S):
        call = ' '.join(m.group(1).split())
        for mode in re.findall(r'\b0[0-7]{3,4}\b', call):
            if int(mode, 8) & 0o002: found.add(('mode', p, call.split(',')[0].strip()))
# neutral names (principle 1): identifiers, strings and comments alike
for p in files(('.c', '.h', '.S')):
    n = sum(len(re.findall(r'agent|ajan', l, re.I)) + len(re.findall(r'\bAI\b', l))
            for l in open(p, errors='replace'))
    if n: found.add(('names', p, n))
# every userspace test is run by some script under tests/
run = ''.join(open(p, errors='replace').read() for p in files(('.sh', '.py', ''), ('tests',)) if os.path.isfile(p))
for p in sorted(os.listdir('userspace')):
    m = re.match(r'(test_\w+)\.c$', p)
    if m and not re.search(r'\b' + m.group(1) + r'\b', run): found.add(('test', m.group(1)))

# dup: a check that runs twice hides a missing test and inflates the count
DUP_ALLOWED = 'tools/gate-dup-allowed.txt'
top, inner = {}, {}
for n, l in enumerate(open('tests/ranix_test.sh', errors='replace'), 1):
    m = re.match(r'(\s*)check\s+"([^"]+)"', l)
    if m: (inner if m.group(1) else top).setdefault(m.group(2), []).append(n)
dup_ok = {l.split()[0] for l in open(DUP_ALLOWED) if l.strip() and not l.startswith('#')} if os.path.exists(DUP_ALLOWED) else set()
dup_bad = []
for name in sorted(set(top) | set(inner)):
    t, i = top.get(name, []), inner.get(name, [])
    if (len(t) > 1 or (t and i)) and name not in dup_ok:
        dup_bad.append(f'dup\ttests/ranix_test.sh\t{name}\tlines {",".join(map(str, sorted(t + i)))}')

# binary: built binaries belong in build/, never next to their sources
binary_bad = []
for dp, dn, fn in os.walk('.'):
    dn[:] = sorted(d for d in dn if not (dp == '.' and d in ('build', '.git', '.cache')))
    for f in sorted(fn):
        q = os.path.join(dp, f)
        try:
            with open(q, 'rb') as h: magic = h.read(4)
        except OSError: continue
        if magic == b'\x7fELF': binary_bad.append(f'binary\t{q[2:]}   (built binary in the source tree: delete it)')

# overwrite: a test file overwritten by another test (needs the tree before the change)
overwrite_bad, kb = [], os.environ.get('GATE_BASE')
if kb:
    import difflib
    for f in sorted(os.listdir('userspace')):
        if not re.match(r'test_\w+\.c$', f): continue
        old = os.path.join(kb, 'userspace', f)
        if not os.path.isfile(old): continue
        a = open(old, errors='replace').read().splitlines(); b = open(os.path.join('userspace', f), errors='replace').read().splitlines()
        if len(a) < 10: continue
        kept = sum(bl.size for bl in difflib.SequenceMatcher(None, a, b, autojunk=False).get_matching_blocks())
        gone = (len(a) - kept) / len(a)
        if gone > 0.80: overwrite_bad.append(f'overwrite\tuserspace/{f}\t{int(gone * 100)}% of {len(a)} lines gone   (another test written over it?)')
else:
    print('gate: note   overwrite check skipped: set GATE_BASE=<tree before the change>')

# lang: the source tree is English (docs/CODING-STYLE.md). Turkish letters are
# allowed only in test data that needs them on purpose, and in THANKS.md,
# where people are named as they ask to be written, letters and all.
LANG_DATA = ('tests/ntfs/', 'THANKS.md')
lang_bad = []
for dp, dn, fn in os.walk('.'):
    dn[:] = sorted(d for d in dn if not (dp == '.' and d in ('build', '.git', '.cache')))
    for f in sorted(fn):
        q = os.path.join(dp, f)[2:]
        if q.startswith(LANG_DATA) or any(d in q for d in VENDORED): continue
        try: txt = open(q, encoding='utf-8').read()
        except (OSError, UnicodeDecodeError): continue
        for i, l in enumerate(txt.split('\n'), 1):
            if re.search('[\u00e7\u011f\u0131\u015f\u00f6\u00fc\u00c7\u011e\u0130\u015e\u00d6\u00dc]', l):
                lang_bad.append(f'lang\t{q}:{i}   (not English: translate it)')

# secret: nothing private may be published. API keys and tokens, private keys,
# passwords in the clear, the maintainers' own paths and home network, private
# e-mail addresses (a third-party copyright line may name its author).
SECRET = [
    ('api key or token', r'sk-ant-[A-Za-z0-9_-]{20,}|\bsk-[A-Za-z0-9]{32,}|\b(AKIA|ASIA)[A-Z0-9]{16}\b'
                         r'|\b(ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{30,}|github_pat_[A-Za-z0-9_]{40,}'
                         r'|\bAIza[0-9A-Za-z_-]{35}\b|\bxox[baprs]-[A-Za-z0-9-]{10,}'
                         r'|\beyJ[A-Za-z0-9_-]{15,}\.eyJ[A-Za-z0-9_-]{15,}\.'),
    ('private key', r'-----BEGIN [A-Z ]*PRIVATE KEY-----'),
    ('password in the clear', r'(?i)\b(password|passwd|secret|api[_-]?key|token)\s*[=:]\s*["\'][^"\'\s$]{8,}["\']'),
    ('private path', r'/home/[a-z]+/|\.config/[a-z0-9_-]+/'),
    ('home network address', r'\b192\.168\.\d{1,3}\.\d{1,3}\b'),
    ('private e-mail', r'[A-Za-z0-9._%+-]+@(gmail|hotmail|outlook|yahoo|icloud)\.com'),
]
# A maintainer's own private names (directories, hosts) stay out of the tree:
# GATE_PRIVATE names a local file of extra patterns, one per line.
if os.environ.get('GATE_PRIVATE'):
    for l in open(os.environ['GATE_PRIVATE']):
        if l.strip() and not l.startswith('#'): SECRET.append(('private name', l.strip()))
SECRET_OK = ('rasifox34@gmail.com',)   # the licensor's published address (SPDX, CONTRIBUTING)
secret_bad = []
import subprocess
# The files to scan: git's list where there is a repository; else (a pod
# workspace has no .git) a walk minus what .gitignore names. Before the walk,
# a workspace gave git an error, an empty list, and a scan that passed having
# read nothing. An empty list is a failure, never a pass.
def tree_files():
    g = subprocess.run(['git', 'ls-files', '-co', '--exclude-standard'], capture_output=True, text=True)
    if g.returncode == 0: return g.stdout.split('\n')
    import fnmatch
    pats = [l.strip() for l in open('.gitignore') if l.strip() and not l.startswith('#')] if os.path.exists('.gitignore') else []
    def ignored(rel, isdir):
        for pt in pats:
            d = pt.endswith('/'); pt = pt.rstrip('/')
            if d and not isdir: continue
            if ('/' in pt and fnmatch.fnmatch(rel, pt.lstrip('/'))) or fnmatch.fnmatch(os.path.basename(rel), pt): return True
        return False
    out = []
    for dp, dn, fn in os.walk('.'):
        rel = os.path.relpath(dp)
        dn[:] = sorted(d for d in dn if d not in ('.git', '.pod-ws') and not ignored(os.path.normpath(os.path.join(rel, d)), True))
        out += [os.path.normpath(os.path.join(rel, f)) for f in sorted(fn) if f != '.pod-ws' and not ignored(os.path.normpath(os.path.join(rel, f)), False)]
    return out
tracked = [t for t in tree_files() if t]
if not tracked:
    secret_bad.append('secret\t.   (no files to scan: neither git nor a walk found any)')
import fnmatch
STRAY = ('*.orig', '*.rej', '*.bak', '*~', '*.swp', '.#*')
for q in sorted(t for t in tracked if not t.startswith('build/')):
    if any(fnmatch.fnmatch(os.path.basename(q), pt) for pt in STRAY):
        secret_bad.append(f'stray\t{q}   (patch or editor leftover: delete it)')
for q in sorted(t for t in tracked if t and t != 'tools/gate.sh' and not t.startswith('build/')):   # this file names the patterns
    if True:
        try: txt = open(q, encoding='utf-8').read()
        except (OSError, UnicodeDecodeError): continue
        maybe = [(what, rx) for what, rx in SECRET if re.search(rx, txt, re.M)]    # few files have any
        if q.endswith('.py'):
            try: compile(txt, q, 'exec', dont_inherit=True)
            except (SyntaxError, ValueError) as e: secret_bad.append(f'syntax\t{q}:{getattr(e, "lineno", 0)}   ({getattr(e, "msg", e)})')
        elif q.endswith('.sh'):
            sh = 'bash' if 'bash' in txt.split('\n', 1)[0] else 'sh'
            e = subprocess.run([sh, '-n'], input=txt, capture_output=True, text=True)
            if e.returncode: secret_bad.append(f'syntax\t{q}   ({e.stderr.strip().splitlines()[0] if e.stderr.strip() else "does not parse"})')
        for i, l in enumerate(txt.split('\n'), 1):
            if l.startswith(('<' * 7 + ' ', '>' * 7 + ' ', '|' * 7 + ' ')):
                secret_bad.append(f'merge\t{q}:{i}   (merge conflict marker: resolve the conflict)')
            for what, rx in maybe:
                m = re.search(rx, l)
                if not m: continue
                if what == 'private e-mail' and ('Copyright' in l or m.group(0) in SECRET_OK): continue
                secret_bad.append(f'secret\t{q}:{i}   ({what}: remove it before it is published)')

def fmt(e): return '\t'.join(str(x) for x in e)
if sys.argv[1:] == ['--baseline']:
    with open(BASELINE, 'w') as f:
        f.write('# tools/gate.sh baseline: existing exceptions, to be fixed and removed, never added to.\n')
        for e in sorted(found, key=fmt): f.write(fmt(e) + '\n')
    print(f'gate: baseline written, {len(found)} entries'); sys.exit(0)
base = {}
for l in open(BASELINE):
    if l.startswith('#') or not l.strip(): continue
    e = l.rstrip('\n').split('\t'); base[tuple(e[:-1]) if e[0] in ('fn', 'names') else tuple(e)] = e[-1]
bad, note = [], []
for e in sorted(found, key=fmt):
    if e[0] in ('fn', 'names'):
        k = tuple(str(x) for x in e[:-1]); was = base.get(k)
        if was is None: bad.append(fmt(e) + ('   (new function over %d lines)' % MAXF if e[0] == 'fn' else '   (new)'))
        elif int(e[-1]) > int(was): bad.append(fmt(e) + f'   (grew from {was})')
        elif int(e[-1]) < int(was): note.append(fmt(e) + f'   (was {was}: run --baseline)')
    elif tuple(str(x) for x in e) not in base: bad.append(fmt(e))
keys = {tuple(str(x) for x in (e[:-1] if e[0] in ('fn', 'names') else e)) for e in found}
note += ['\t'.join(k) + '   (fixed: run --baseline)' for k in base if k not in keys]
for n in note: print('gate: note  ', n)
bad += init_bad + dup_bad + overwrite_bad + binary_bad + lang_bad + secret_bad
for b in bad: print('gate: FAIL  ', b)
print(f'gate: {len(found)} known exceptions, {len(bad)} new' + (' -- needs a fix or a human decision' if bad else ', ok'))
sys.exit(1 if bad else 0)
PY
