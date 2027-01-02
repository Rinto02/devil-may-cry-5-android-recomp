import os, subprocess, sys, tempfile
root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
with tempfile.TemporaryDirectory() as d:
    open(os.path.join(d, 'chunk-0000.c'), 'w').write(
        'RECOMP_TODO(0x140001000, "rcl eax, cl");\n'
        'RECOMP_TODO(0x140001004, "div32: divide by zero");\n'
        '/* std (DF=1 unsupported; string ops assume forward) */\n')
    open(os.path.join(d, 'supp-r1-0000.c'), 'w').write(
        'void L_0(CPU *c) { RECOMP_TODO(0x140002000, "lift error"); }\n')
    out = subprocess.check_output(
        [sys.executable, os.path.join(root, 'tools', 'scan_generated.py'), d],
        text=True)
assert 'files=2 untranslated_sites=3' in out, out
assert 'rcl' in out and 'lift error' in out and 'std (silently' in out, out
assert 'divide' not in out, out
print('scan_generated OK')
