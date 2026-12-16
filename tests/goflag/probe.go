package main

import (
  "encoding/json"
  "flag"
  "os"
  "time"
)

type result struct { OK bool `json:"ok"`; Error string `json:"error"`; Args []string `json:"args"`; B bool `json:"b"`; S string `json:"s"`; I int `json:"i"`; I64 int64 `json:"i64"`; U uint `json:"u"`; D string `json:"d"`; Usage string `json:"usage"` }
func main() {
  f:=flag.NewFlagSet("goflag",flag.ContinueOnError); var usage string; f.SetOutput(&stringWriter{&usage})
  b:=f.Bool("b",false,"boolean flag"); s:=f.String("s","","string flag"); i:=f.Int("i",-7,"integer flag"); i64:=f.Int64("i64",-9,"int64 flag"); u:=f.Uint("u",11,"unsigned flag"); d:=f.Duration("d",1500*time.Millisecond,"duration flag")
  err:=f.Parse(os.Args[1:]); r:=result{err==nil, "", f.Args(), *b,*s,*i,*i64,*u,d.String(),usage}; if err!=nil {r.Error=err.Error()}; json.NewEncoder(os.Stdout).Encode(r)
}
type stringWriter struct { p *string }; func (w *stringWriter) Write(b []byte)(int,error){*w.p+=string(b); return len(b),nil}
