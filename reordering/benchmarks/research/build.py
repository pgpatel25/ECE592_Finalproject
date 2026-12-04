#!/usr/bin/env python3
import json
import os
from pathlib import Path
import shlex
import subprocess
from common import DPDK
here=Path(__file__).resolve().parent
out=here/'build';out.mkdir(exist_ok=True)
env={**os.environ,'PKG_CONFIG_PATH':str(DPDK/'build/meson-uninstalled')}
flags=shlex.split(subprocess.check_output(['pkg-config','--cflags','libdpdk'],env=env,text=True))
libs=shlex.split(subprocess.check_output(['pkg-config','--static','--libs','libdpdk'],env=env,text=True))
libs=['-l:libacl.so.1' if x=='-lacl' else x for x in libs]
cmd=['cc','-O3','-g','-std=gnu11','-march=native','-Wall','-Wextra']+flags+[str(here/'arrival.c'),'-o',str(out/'arrival')]+libs
(out/'build-command.json').write_text(json.dumps(cmd,indent=2))
with (out/'build.log').open('w') as f: result=subprocess.run(cmd,stdout=f,stderr=subprocess.STDOUT)
if result.returncode: raise SystemExit('Build failed; see '+str(out/'build.log'))
print(out/'arrival')
