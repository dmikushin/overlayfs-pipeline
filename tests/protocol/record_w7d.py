#!/usr/bin/env python3
"""Re-record W7D config/logs goldens from Go request children, never C++."""
import json, os, pathlib, re, shutil, subprocess, sys, tempfile

repo = pathlib.Path(__file__).resolve().parents[2]
out = pathlib.Path(__file__).resolve().parent / "w7d"
cases = [("config-project", ["config", "-project", "alpha"], "base"), ("config-absent", ["config", "-project", "missing"], "base"), ("config-empty", ["config"], "base"), ("config-project-stored", ["config", "-project", "alpha"], "base"), ("logs-missing", ["logs", "5f5f5f5f5f5f"], "base"), ("logs-old", ["logs", "0123456789ab"], "base"), ("logs-transcript", ["logs", "abababababab"], "base"), ("logs-full-argv", ["logs", "-full-argv", "0123456789ab"], "base"), ("logs-project", ["logs", "-project", "alpha"], "base"), ("logs-previous-unreadable", ["logs", "0123456789ab"], "previous-unreadable"), ("logs-legacy-ref", ["logs", "0123456789ab"], "legacy-ref"), ("explain-finished", ["explain", "111111111111"], "base"), ("explain-refused", ["explain", "222222222222"], "base"), ("explain-unknown", ["explain", "333333333333"], "base"), ("explain-malformed", ["explain", "not-an-id"], "base"), ("explain-full-argv", ["explain", "-full-argv", "111111111111"], "base"), ("explain-transcript", ["explain", "abababababab"], "base"), ("explain-missing-command", ["explain", "444444444444"], "missing-command"), ("explain-missing-args", ["explain", "555555555555"], "missing-args"), ("explain-empty-argv-redaction", ["explain", "666666666666"], "empty-argv"), ("explain-full-unreadable", ["explain", "-full-argv", "111111111111"], "argv-unreadable"), ("explain-full-malformed", ["explain", "-full-argv", "not-an-id"], "base"), ("explain-full-unknown", ["explain", "-full-argv", "777777777777"], "base")]

def put(p, s): p.write_text(s)
def fixture(root, variant):
    f=root/'f'; (f/'requests').mkdir(parents=True); (f/'projects').mkdir(); (root/'src/alpha').mkdir(parents=True)
    previous = f/'previous-audit.jsonl'
    put(f/'audit.jsonl.3','{"time":"t-old","request":"0123456789ab","msg":"client request started","op":"daemon","argv":{"command":"exec","args":0,"ref":"000000000001"}}\n')
    if variant == 'legacy-ref':
        put(f/'audit.jsonl','{"time":"t1","level":"INFO","msg":"ran echo s3cret now","request":"0123456789ab","argv":{"command":"exec","args":0,"ref":"000000000001"}}\n')
        put(f/'audit-argv.jsonl','{"ref":"000000000001","argv":["exec","echo","s3cret","now"]}\n')
    else:
        put(f/'audit.jsonl','{"time":"t1","level":"INFO","msg":"picked by project","project":"alpha","request":"0123456789ab"}\n{"time":"t2","level":"INFO","msg":"picked by argv","argv":["down","-project","alpha"],"request":"0123456789ab"}\n{"time":"t3","level":"INFO","msg":"picked by snapshot","snapshot":"alpha.1.git-x","request":"0123456789ab"}\n{"time":"t4","level":"INFO","msg":"not picked: taskfile","train":"alphabet","request":"0123456789ab"}\n{"time":"t5","level":"ERROR","msg":"failed: echo s3cret","error":"exit 1 after echo s3cret","project":"alpha","snapshot":"alpha.1.git-x","request":"0123456789ab"}\n{"time":"t7","level":"INFO","msg":"client request started","request":"111111111111","peer_uid":"1000","peer_pid":"42","argv":{"command":"up","project":"alpha","args":2,"ref":"000000000002"},"invocation":"start","op":"up"}\n{"time":"t8","level":"INFO","msg":"snapshot committed","request":"111111111111","snapshot":"alpha.2.git-finished","invocation":"publish","op":"up"}\n{"time":"t9","level":"INFO","msg":"client request finished","request":"111111111111","exit":0,"invocation":"finish","op":"up"}\n{"time":"t10","level":"ERROR","msg":"client request refused: paused","error":"paused by operator","request":"222222222222","invocation":"refuse","op":"up"}\n{not json\n{"time":"t6","level":"INFO","msg":"not picked: another project","project":"beta"}\n')
        put(f/'audit-argv.jsonl','{"ref":"000000000002","argv":["up","-project","alpha","token-secret"]}\n')
        if variant == 'missing-command':
            put(f/'audit.jsonl','{"time":"t11","request":"444444444444","argv":{"project":"alpha","args":2,"ref":"missing"}}\n')
        elif variant == 'missing-args':
            put(f/'audit.jsonl','{"time":"t12","request":"555555555555","argv":{"command":"up","project":"alpha","ref":"missing"}}\n')
        elif variant == 'empty-argv':
            put(f/'audit.jsonl','{"time":"t13","request":"666666666666","argv":[]}\n{"time":"t14","level":"ERROR","msg":"the secret s3cret leaked","request":"666666666666","argv":["exec","s3cret"]}\n')
        elif variant == 'argv-unreadable':
            (f/'audit-argv.jsonl').chmod(0)
    if variant == 'previous-unreadable':
        put(previous,'unreadable\n'); previous.chmod(0)

    put(f/'requests/abababababab.log','time=2026-12-14T08:00:00Z level=INFO msg="started" component=workspaced op=exec\nthe tool said echo s3cret twice, echo s3cret\n')
    file=f'version: 1\nproject: alpha\npath: {root}/src/alpha\n'; put(f/'projects/alpha.json',json.dumps({'file':file,'epoch':1,'down':False,'owner':1000,'kind':'git'})+'\n')
    for d in ('root','s','state','view'): (root/d).mkdir()
    cfg={'root':str(root/'root'),'socket':str(root/'s/plugin.sock'),'state':str(root/'state'),'view':str(root/'view'),'projects':str(f/'projects'),'project_paths':[str(root/'src')],'control':str(root/'s/control.sock'),'log_file':str(f/'audit.jsonl'),'log_max_bytes':4096,'log_keep':4,'checkpoint_depth':2,'maintenance_every':1,'lock_timeout_seconds':1,'publication_wait_seconds':1,'sweep_timeout_seconds':1,'reap_interval_seconds':1,'request_timeout_seconds':1,'cleanup_timeout_seconds':1,'max_clients':1,'max_clients_per_uid':1,'min_free_bytes':0,'max_backend_bytes':0,'user_quota':'off'}
    if variant == 'previous-unreadable': cfg['previous_log_file'] = str(previous)
    put(root/'config.json',json.dumps(cfg)+'\n')

def normalize_volatile(s):
    return re.sub(r'(?<![A-Za-z0-9_])(time|invocation|pid)=([^ ]+)', r'\1=<\1>', s)
def block(k,s): return f'{k}: \n' if not s else f'{k}: |\n'+''.join('  '+x+'\n' for x in normalize_volatile(s).rstrip('\n').split('\n'))
root=pathlib.Path('/home/marcusmae/scratch/wst/w7d/serv')
shutil.rmtree(root,ignore_errors=True)
root.mkdir(parents=True)
try:
    binary=root/'workspaced'
    subprocess.run(['go','build','-tags','testhooks','-o',str(binary),'./cmd/workspaced'],cwd=repo,env=os.environ|{'GO111MODULE':'on'},check=True)
    for number,(name,argv,variant) in enumerate(cases):
        shutil.rmtree(root/'f',ignore_errors=True)
        for d in ('root','s','state','view','src'): shutil.rmtree(root/d,ignore_errors=True)
        fixture(root, variant)
        env=os.environ|{'BUILD_SNAPSHOTTER_CONFIG':str(root/'config.json'),'BUILD_SNAPSHOTTER_REQUEST':f'{number:012x}','BUILD_SNAPSHOTTER_PEER_UID':str(os.getuid()),'BUILD_SNAPSHOTTER_PEER_PID':str(os.getpid()),'BUILD_SNAPSHOTTER_PEER_CMDLINE':'record_w7d.py','BUILD_SNAPSHOTTER_DAEMON_PID':str(os.getpid())}
        run=subprocess.run([str(binary),argv[0],'-config',str(root/'config.json'),*argv[1:]],env=env,text=True,capture_output=True)
        text=f"argv: {' '.join(argv)}\nfds: stdin stdout stderr\nquiet: false\nframing: \nreply.request: {number:012x}\nreply.exit: {run.returncode}\nreply.error: \n"+block('stdout',run.stdout)+block('stderr',run.stderr)
        if name in ('explain-full-unreadable', 'explain-full-malformed', 'explain-full-unknown'):
            text += block('audit', (root/'f'/'audit.jsonl').read_text())
        put(out/(name+'.golden'),text)
finally:
    shutil.rmtree(root,ignore_errors=True)
