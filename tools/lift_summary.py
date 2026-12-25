#!/usr/bin/env python3
"""Summarize a local lift run. Counts only; never copies generated code."""
import json, os, re, sys
def main(root, out):
    files=[]; todo=unres=funcs=0
    for dp,_,fns in os.walk(root):
        for fn in fns:
            if fn.endswith(('.c','.cpp','.h','.hpp','.txt','.json')):
                p=os.path.join(dp,fn); files.append(p)
                try: t=open(p,errors='ignore').read()
                except OSError: continue
                todo+=t.count('RECOMP_TODO')+t.count('TODO')
                unres+=len(re.findall(r'unresolved|UNRESOLVED|unknown_target',t))
                funcs+=len(re.findall(r'func_[0-9a-fA-F]+|sub_[0-9a-fA-F]+',t))
    s={'generated_files':len(files),'function_refs':funcs,'todo_count':todo,'unresolved_count':unres}
    json.dump(s,open(out,'w'),indent=2); print(json.dumps(s))
if __name__=='__main__':
    if len(sys.argv)!=3: sys.exit('usage: lift_summary.py <generated_dir> <out.json>')
    main(sys.argv[1],sys.argv[2])
