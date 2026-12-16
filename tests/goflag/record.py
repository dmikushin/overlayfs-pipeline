#!/usr/bin/env python3
"""Record Go flag.FlagSet results for the C++ goflag corpus."""
import json, os, pathlib, subprocess
root=pathlib.Path(__file__).resolve().parent
binary=root/"probe"
subprocess.run(["go","build","-o",str(binary),"probe.go"],cwd=root,env=os.environ|{"GO111MODULE":"on"},check=True)
values=["-b","-b=false","-b=bad","-s=x","-s","x","-i=1_000","-i"," 7","-i=0x10","-i=999999999999999999999999","-i64=-9223372036854775808","-i64=9223372036854775808","-u=0xff","-u=-1","-d=1.5s","-d=1h2m3.4s","-d=bogus","-d=300000000000h","--","word","word","---bad","-help"] + [f"-s=value{n}" for n in range(20)]
# The reviewer's probe cases: PrintDefaults shapes (back-quoted names, a
# one-letter bool, zero Duration), strconv base-prefix underscores, the
# duration unit and sign edges, and Go's boolValue.Set zero on failure.
reviewer_cases = [
 ["-b=false","x"], ["-b","false","x"], ["-b=0","-b=T"], ["-s=","x"], ["-i="], ["--","-b"], ["-","-b"], ["---x"], ["-=x"], ["--=x"],
 ["-i=0x1F"], ["-i=0o17"], ["-i=0b101"], ["-i=1_000_000"], ["-i=+5"], ["-i=-0x10"], ["-i= 7"], ["-i=7 "], ["-i=9223372036854775808"], ["-i=-9223372036854775809"],
 ["-i=0x_1f"], ["-i=1__0"], ["-i=_1"], ["-i=0_7"], ["-i=08"], ["-u=-1"], ["-u=-0"], ["-u=+1"], ["-u=18446744073709551616"], ["-u=0b_1"],
 ["-d=1h2m"], ["-d=-1.5s"], ["-d=1e3s"], ["-d=5x"], ["-d=1"], ["-d=-"], ["-d=+"], ["-d=.s"], ["-d=1.s"], ["-d=.5s"],
 ["-d=1µs"], ["-d=1μs"], ["-d=1.000000000000000000001s"], ["-d=-9223372036854775808ns"], ["-d=9223372036854775808ns"], ["-d=2562047h47m16.854775807s"], ["-d=0.3333333333333h"], ["-d=1.0000000001h"], ["-d=+0"], ["-d=-0"],
 ["-h"], ["-help"], ["--help"], ["-h=1"], ["-nope"], ["-s"], ["-i"], ["-list=a","-list","b","--list=c"], ["-verbose=false","-name=","-count=0","-timeout=0s"], ["-timeout=3s","-size=4","-zi64=5","-name=q\"t"],
 ["-b","-b=nottrue"], ["-s=-b","-b"], ["-s","--","x"], ["x","-b"], [""], ["-"], ["--"], ["-d","1ns"], ["-d","-1ns","rest"], ["-i64=0X7fffffffffffffff"],
]
cases=[]
for a in values:
 for b in [[],["-s","last"],["word","-b"],["-b","-b=false"],["-i=7","-i=8"]]:
  reviewer_cases.append([a,*b])
for argv in reviewer_cases:
 p=subprocess.run([str(binary),*argv],text=True,capture_output=True,check=True)
 cases.append({"argv":argv,"result":json.loads(p.stdout)})
assert len(cases)>=290
(root/"goflag.json").write_text(json.dumps(cases,indent=2)+"\n")
binary.unlink()
