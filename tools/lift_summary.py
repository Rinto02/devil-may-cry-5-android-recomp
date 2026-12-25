#!/usr/bin/env python3
"""Summarize a local lift run. Counts only; never copies generated code."""
import json, os, re, sys
# Postprocess div/idiv #DE guards are implemented semantics emitted
# through RECOMP_TODO; they must not inflate the untranslated count
# (device todo_count jumped 464 -> 4072 from guard text alone).
GUARD = re.compile(r'RECOMP_TODO\([^)]*"(?:i?div\d*: )?(?:divide by zero|quotient overflow)"\)')
def main(root, out):
    files=[]; todo=guard=unres=funcs=0
    for dp,_,fns in os.walk(root):
        for fn in fns:
            if fn.endswith(('.c','.cpp','.h','.hpp','.txt','.json')):
                p=os.path.join(dp,fn); files.append(p)
                try: t=open(p,errors='ignore').read()
                except OSError: continue
                guard+=len(GUARD.findall(t)); t=GUARD.sub('',t)
                todo+=t.count('RECOMP_TODO')+t.count('TODO')
                unres+=len(re.findall(r'unresolved|UNRESOLVED|unknown_target',t))
                funcs+=len(re.findall(r'func_[0-9a-fA-F]+|sub_[0-9a-fA-F]+',t))
    s={'generated_files':len(files),'function_refs':funcs,'todo_count':todo,'todo_guard_count':guard,'unresolved_count':unres}
    json.dump(s,open(out,'w'),indent=2); print(json.dumps(s))
if __name__=='__main__':
    if len(sys.argv)!=3: sys.exit('usage: lift_summary.py <generated_dir> <out.json>')
    main(sys.argv[1],sys.argv[2])
