"""pyslim.py <python root> <out root> <script>...: copy only the parts of a standalone Python that DAISY's tools import.
Run with that Python itself, so module lookup resolves inside its own standard library. The interpreter binary is
self-contained (no libpython), so the copy is bin/python3.12 plus the imported modules and their compiled extensions."""
import sys, os, shutil, modulefinder
src, out, scripts = os.path.realpath(sys.argv[1]), os.path.abspath(sys.argv[2]), sys.argv[3:]   # the real folder: module paths are reported that way
lib = os.path.join(src, 'lib', 'python3.12')
# startup modules (encodings, site and friends) plus everything the scripts reach
need = set(sys.modules.values())
class _Finder(modulefinder.ModuleFinder):
    # a DAISY module run as a script that imports its package siblings relatively (tools/glift: "from . import core",
    # with a plain-import fallback at run time) made modulefinder raise "relative importpath too deep" and stopped the
    # app build; such an import names DAISY's own files, which are scanned as scripts in their own right
    def determine_parent(self, caller, level=-1):
        try:
            return super().determine_parent(caller, level)
        except ImportError as e:
            if 'too deep' not in str(e): raise
            return modulefinder.Module('_daisy_sibling')   # "from . import x" at top level: a name that resolves to nothing
for s in scripts:
    f = _Finder(path=[os.path.dirname(os.path.abspath(s)), os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(s))), 'pe2mac')] + sys.path)
    f.run_script(s); need |= set(f.modules.values())
files = set()
for m in need:
    p = getattr(m, '__file__', None)
    if not p or not os.path.abspath(p).startswith(src + os.sep): continue
    p = os.path.abspath(p); files.add(p)
    if os.path.basename(p) == '__init__.py': files.add(p)
for d in ('encodings',):   # codecs are looked up by name at run time
    for f in os.listdir(os.path.join(lib, d)):
        if f.endswith('.py'): files.add(os.path.join(lib, d, f))
files.add(os.path.join(src, 'bin', 'python3.12'))
os.makedirs(os.path.join(out, 'lib', 'python3.12', 'lib-dynload'), exist_ok=True)   # how Python finds its exec_prefix
# capstone asks sysconfig for paths, which loads the build settings by name; its paths name the folder it was unpacked
# into, so they are put back to the upstream build prefix
sc = os.path.join(lib, '_sysconfigdata__darwin_darwin.py'); q = os.path.join(out, 'lib', 'python3.12', os.path.basename(sc))
t = open(sc).read().replace(src, '/install')
import re; t = re.sub(r'[^\'" ]*/inst/' + re.escape(os.path.basename(src.rstrip('/'))), '/install', t)   # also the folder it was first unpacked into, on any Mac
if os.path.expanduser('~') in t: sys.exit('pyslim: the build settings still name this Mac')
open(q, 'w').write(t)
# PYSLIM_TARGET: the same Python for the other CPU (an Intel Mac cannot run the arm64 one): the list comes from this
# run, the files from that root; the two have the same standard library and the same extension file names
tgt = os.path.realpath(os.environ['PYSLIM_TARGET']) if os.environ.get('PYSLIM_TARGET') else src
for p in sorted(files):
    r = os.path.relpath(p, src); q = os.path.join(out, r); os.makedirs(os.path.dirname(q), exist_ok=True)
    if not os.path.exists(os.path.join(tgt, r)): sys.exit(f'pyslim: {r} is missing from {tgt}')
    shutil.copy2(os.path.join(tgt, r), q)
os.symlink('python3.12', os.path.join(out, 'bin', 'python3'))
print(len(files), 'files')
