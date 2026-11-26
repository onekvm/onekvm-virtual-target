#!/usr/bin/env python3
"""Run a device's QEMU command without a shell; keep its PID available to tools."""
import json
import os
from pathlib import Path
import sys


root = Path(__file__).resolve().parent
config = json.loads((root / 'main-launch.json').read_text())
if sys.argv[1:] == ['--check']:
    print(json.dumps(config, indent=2))
    sys.exit(0)
if sys.argv[1:]:
    raise SystemExit('usage: run-vm.py [--check]')
environment = dict(os.environ, **config['environment'])
(root / 'qemu.pid').write_text(str(os.getpid()))
os.execvpe(config['command'][0], config['command'], environment)
