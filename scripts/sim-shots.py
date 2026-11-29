#!/usr/bin/env python3
"""Capture the termulator screenshot set from the booted iOS Simulator.

A headless simulator (no Simulator.app) only paints the first frame after an
app launch, and its WebView terminal needs a repaint kick, so each scene is:
  launch (Init Command = bootstrap that writes /tmp/s and runs scene N)
  -> settle -> appearance toggle (forces WebKit to composite) -> screenshot.

The bootstrap keeps the argv short so `top` shows a clean command line.
"""
import os, subprocess, sys, time, plistlib, hashlib

RAW = os.path.expanduser('~/Downloads/termulator-shots/raw')
os.makedirs(RAW, exist_ok=True)
for f in os.listdir(RAW):
    os.remove(os.path.join(RAW, f))

N_SCENES = 9
SETTLE = 14

def sh(*a):
    return subprocess.run(a, capture_output=True, text=True)

def container():
    return sh('xcrun', 'simctl', 'get_app_container', 'booted', 'dev.isteeb.linuxkit', 'data').stdout.strip()

scene_src = open('/tmp/shot-script.sh').read()

def bootstrap(n):
    # Write the scene script to /tmp/s, then run it for scene n.
    # Use a quoted heredoc so nothing in the script is expanded by the outer sh.
    return ('/bin/sh', '-c',
            "cat > /tmp/s <<'__SCENE__'\n" + scene_src + "\n__SCENE__\nexec /bin/sh /tmp/s " + str(n))

sh('xcrun', 'simctl', 'status_bar', 'booted', 'override', '--time', '9:41',
   '--dataNetwork', 'wifi', '--wifiMode', 'active', '--wifiBars', '3',
   '--batteryState', 'charged', '--batteryLevel', '100')

seen = set()
for i in range(1, N_SCENES + 1):
    sh('xcrun', 'simctl', 'terminate', 'booted', 'dev.isteeb.linuxkit')
    time.sleep(1.5)
    data = container()
    if data:
        sh('rm', '-rf', data + '/Library/Saved Application State/dev.isteeb.linuxkit.savedState',
           data + '/Library/Preferences/dev.isteeb.linuxkit.plist')
    plistlib.dump({'Init Command': list(bootstrap(i))}, open('/tmp/domain.plist', 'wb'))
    sh('xcrun', 'simctl', 'spawn', 'booted', 'defaults', 'delete', 'dev.isteeb.linuxkit')
    sh('xcrun', 'simctl', 'spawn', 'booted', 'defaults', 'import', 'dev.isteeb.linuxkit', '/tmp/domain.plist')
    sh('xcrun', 'simctl', 'launch', 'booted', 'dev.isteeb.linuxkit')
    time.sleep(SETTLE)
    # repaint kick
    sh('xcrun', 'simctl', 'ui', 'booted', 'appearance', 'light'); time.sleep(1.2)
    sh('xcrun', 'simctl', 'ui', 'booted', 'appearance', 'dark'); time.sleep(1.8)
    p = f'{RAW}/iphone-{i:02d}.png'
    sh('xcrun', 'simctl', 'io', 'booted', 'screenshot', p)
    h = hashlib.md5(open(p, 'rb').read()).hexdigest()[:10]
    dup = 'DUPLICATE!' if h in seen else 'ok'
    seen.add(h)
    print(f'scene {i}: {h} {dup}')

sh('xcrun', 'simctl', 'terminate', 'booted', 'dev.isteeb.linuxkit')
print('done')
