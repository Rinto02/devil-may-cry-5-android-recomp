#!/usr/bin/env bash
# Synthetic mock: fake pcrecomp tools, no game files. Verifies staged
# catalog -> chunked lift -> resume -> summary wiring.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
mkdir -p "$T/pc/tools"
cat > "$T/pc/tools/disasm64.py" <<'PY'
import sys
a=sys.argv[1:]
assert a[1]=='-o' and a[3]=='--funcs-txt', a
open(a[2],'w').write('{}')
with open(a[4],'w') as f:
    for i in range(25): f.write('0x%X 10 sub_%x\n' % (0x140001000+i*16, i))
print('[*] functions: 25')
PY
cat > "$T/pc/tools/lift64_cpu.py" <<'PY'
import sys
pe,funcs,out=sys.argv[1],sys.argv[2],sys.argv[3]; addrs=sys.argv[4:]
assert addrs, 'chunk addresses required'
import fcntl,os,time
lockp=os.path.join(os.path.dirname(out),'..','conc.lock')
def bump(delta):
    with open(lockp,'a+') as lf:
        fcntl.flock(lf,fcntl.LOCK_EX); lf.seek(0)
        cur,mx=(lf.read().split()+['0','0'])[:2]; cur=int(cur)+delta; mx=max(int(mx),cur)
        lf.seek(0); lf.truncate(); lf.write('%d %d'%(cur,mx))
bump(1); time.sleep(0.3); bump(-1)
with open(out,'w') as f:
    for a in addrs: f.write('func_%s RECOMP_TODO unresolved\n' % a[2:])
PY
printf 'MZ fake' > "$T/fake.exe"
mkdir -p "$T/out"; echo '{"vex_ymm_zmm":0}' > "$T/out/insn-counts.json"
run() { DMC5_LIFT_SKIP_SHA=1 LIFT_OUT="$T/out" PCRECOMP_DIR="$T/pc" \
  MIN_FREE_MB="${MIN_FREE_MB:-0}" CHUNK=10 MAX_CHUNKS=2 WORKERS=2 bash "$ROOT/tools/lift_pipeline.sh" "$T/fake.exe"; }
run > "$T/run1.log"; grep -q 'chunks done 2/3' "$T/run1.log"
grep -q 'workers=2' "$T/run1.log"; grep -q 'rate=~' "$T/run1.log"
python3 - "$T/out/conc.lock" <<'PYC'
import sys
cur,mx=open(sys.argv[1]).read().split()
assert int(mx)>=2, ('chunks did not run in parallel',cur,mx)
print('lift pipeline parallel: max concurrency',mx)
PYC
run > "$T/run2.log"; grep -q 'chunks done 3/3' "$T/run2.log"
python3 - "$T/out/lift-summary.json" <<'PY'
import json,sys
s=json.load(open(sys.argv[1]))
assert s['chunks_done']==3 and s['chunks_total']==3, s
assert s['catalog_functions']==25 and s['generated_files']==3, s
assert s['todo_count']>=25 and s['unresolved_count']==25, s
assert s['stop_reason']=='complete' and s['chunk_size']==10, s
print('lift pipeline mock: ok', s)
PY

# No-guard regression (owner order): absurd MIN_FREE_MB must NOT stop
# the pipeline; RAM/temp are log-only. MAX_CHUNKS=2 caps this run.
rm -rf "$T/out/generated"; mkdir -p "$T/out/generated"
MIN_FREE_MB=999999999 run > "$T/run3.log"
grep -q 'chunks done 2/3' "$T/run3.log"
grep -q 'status: MemAvailable=' "$T/run3.log"
! grep -q 'STOP: guard' "$T/run3.log"
python3 - "$T/out/lift-summary.json" <<'PY2'
import json,sys
s=json.load(open(sys.argv[1]))
assert s['chunks_done']==2 and s['chunks_total']==3, s
assert s['catalog_functions']==25, s
assert not s['stop_reason'].startswith('guard'), s
print('lift pipeline no-guard: ok', s)
PY2
