#!/usr/bin/env python3
"""Re-capture selected scenes only (same mechanism as sim-shots.py)."""
import os, sys, time, plistlib, hashlib, subprocess
sys.path.insert(0, os.path.dirname(__file__))
RAW = os.path.expanduser('~/Downloads/termulator-shots/raw')
SETTLE = 14
def sh(*a): return subprocess.run(a, capture_output=True, text=True)
def container(): return sh('xcrun','simctl','get_app_container','booted','dev.isteeb.linuxkit','data').stdout.strip()
scene_src = open('/tmp/shot-script.sh').read()
def bootstrap(n):
    return ('/bin/sh','-c', "cat > /tmp/s <<'__SCENE__'\n"+scene_src+"\n__SCENE__\nexec /bin/sh /tmp/s "+str(n))
sh('xcrun','simctl','status_bar','booted','override','--time','9:41','--dataNetwork','wifi','--wifiMode','active','--wifiBars','3','--batteryState','charged','--batteryLevel','100')
for i in [int(x) for x in sys.argv[1:]]:
    sh('xcrun','simctl','terminate','booted','dev.isteeb.linuxkit'); time.sleep(1.5)
    d = container()
    if d: sh('rm','-rf', d+'/Library/Saved Application State/dev.isteeb.linuxkit.savedState', d+'/Library/Preferences/dev.isteeb.linuxkit.plist')
    plistlib.dump({'Init Command': list(bootstrap(i))}, open('/tmp/domain.plist','wb'))
    sh('xcrun','simctl','spawn','booted','defaults','delete','dev.isteeb.linuxkit')
    sh('xcrun','simctl','spawn','booted','defaults','import','dev.isteeb.linuxkit','/tmp/domain.plist')
    sh('xcrun','simctl','launch','booted','dev.isteeb.linuxkit'); time.sleep(SETTLE)
    sh('xcrun','simctl','ui','booted','appearance','light'); time.sleep(1.2)
    sh('xcrun','simctl','ui','booted','appearance','dark'); time.sleep(1.8)
    p=f'{RAW}/iphone-{i:02d}.png'
    sh('xcrun','simctl','io','booted','screenshot',p)
    print(f'scene {i}: {hashlib.md5(open(p,"rb").read()).hexdigest()[:10]}')
sh('xcrun','simctl','terminate','booted','dev.isteeb.linuxkit')
