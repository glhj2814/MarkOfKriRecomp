"""pc_check_faults.py <MokPcCheck.exe>: runs it with drivers that hang, crash or are missing (made up inside its child processes) and checks the answers."""
import json, subprocess, sys, time
from pathlib import Path
exe = Path(sys.argv[1]).resolve()
failed = 0
def run(*args):
    t = time.monotonic()
    p = subprocess.run([str(exe), *args], capture_output=True, timeout=60, creationflags=subprocess.CREATE_NO_WINDOW)
    return p.returncode, p.stdout, time.monotonic() - t
def check(what, ok, more=''):
    global failed
    failed += not ok
    print('PASS' if ok else 'FAIL', what, more)
code, out, seconds = run()
real = json.loads(out)
check('normal run', code == 0 and real['recommended'], f'{real["recommended"]}, {seconds:.2f} s')
for probe in ('dxgi', 'd3d11', 'd3d12', 'vulkan'):
    for fault, word in (('missing', 'missing'), ('crash', 'crashed'), ('hang', 'timed out')):
        code, out, seconds = run('--test-fault', f'{probe}={fault}', '--limit', '4000')
        d = json.loads(out)
        ok = code == 0 and d['checks'][probe] == word and seconds < 6 and d['recommended']
        if probe == 'vulkan':
            ok = ok and d['recommended'] != 'vulkan'
        check(f'{probe} {fault}', ok, f'-> {d["recommended"]}, {seconds:.2f} s')
code, out, _ = run('--format', 'ini')
check('ini', code == 0 and out.startswith(b'[pc]\r\nrecommended=' + real['recommended'].encode()))
check('wrong use', run('--what')[0] == 2)
sys.exit(failed)
