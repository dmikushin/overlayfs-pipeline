#!/usr/bin/env python3
"""Record Go flag.FlagSet results for the C++ goflag corpus."""
import json, os, pathlib, subprocess
root=pathlib.Path(__file__).resolve().parent
binary=root/"probe"
subprocess.run(["go","build","-o",str(binary),"probe.go"],cwd=root,env=os.environ|{"GO111MODULE":"on"},check=True)
values=["-b","-b=false","-b=bad","-s=x","-s","x","-i=1_000","-i"," 7","-i=0x10","-i=999999999999999999999999","-i64=-9223372036854775808","-i64=9223372036854775808","-u=0xff","-u=-1","-d=1.5s","-d=1h2m3.4s","-d=bogus","-d=300000000000h","--","word","word","---bad","-help"] + [f"-s=value{n}" for n in range(20)]
cases=[]
for a in values:
 for b in [[],["-s","last"],["word","-b"],["-b","-b=false"],["-i=7","-i=8"]]:
  argv=[a,*b]
  p=subprocess.run([str(binary),*argv],text=True,capture_output=True,check=True)
  cases.append({"argv":argv,"result":json.loads(p.stdout)})
assert len(cases)>=200
(root/"goflag.json").write_text(json.dumps(cases,indent=2)+"\n")
binary.unlink()
