#!/usr/bin/env python3
"""One picture per eye of what passthrough shows right now, saved on this PC.

Nothing is switched or restarted. It works in every mode:
  ir           IR passthrough (needs Full-res setup; the stock size is saved too)
  colour-new   Full-size colour, NEW
  black-white  Full-size black and white
  colour-old   Full-size colour, OLD
  camera       Full-size pink view
  colour       normal colour

These are the camera pictures behind passthrough, without apps or menus. The headset
must be on your head (awake), with root on.

  python tools/quest_picture.py [--eye both|left|right] [--serial IP:PORT] [--out DIR]
"""
import argparse
import datetime
import json
import subprocess
import sys
from pathlib import Path

from quest_pictures import BASE, WORK, connect, turn_upright


def current_mode(headset):
    """Which passthrough is on: the names in this module's help."""
    state = headset.decoder_state()
    if state == 'IR active':
        return 'ir'
    if state != 'colour active':
        return 'colour'
    _, text = headset.shell(f'cat {BASE}/colour.json 2>/dev/null')
    try:
        settings = json.loads(text)
    except ValueError:
        settings = {}
    if settings.get('cameraView'):
        return 'camera'
    _, cameras = headset.shell(f'sh {BASE}/ir1280.sh status')
    if 'chip colour: on' in cameras:
        return 'black-white' if settings.get('grey') else 'colour-new'
    return 'colour-old'


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--eye', choices=['both', 'left', 'right'], default='both')
    parser.add_argument('--serial', help='adb serial or IP:PORT of the headset')
    parser.add_argument('--out', help='folder on this PC (default: Pictures/QuestIR)')
    options = parser.parse_args()
    out = Path(options.out) if options.out else Path.home() / 'Pictures' / 'QuestIR'
    headset = connect(options.serial)
    if headset.shell('dumpsys power | grep -c mWakefulness=Awake')[1] != '1':
        raise SystemExit('The headset is asleep: put it on, then run this again')

    mode = current_mode(headset)
    print(f'Taking a picture ({mode})...')
    headset.shell(f'rm -rf {WORK}; mkdir -p {WORK}')
    code, text = headset.shell(f'sh {BASE}/ir1280.sh picture {WORK}', timeout=180)
    _, listing = headset.shell(f'ls {WORK}')
    names = [name for name in listing.split() if name.endswith('.png') and not name.endswith('-compare.png')]
    if code or not names:
        headset.shell(f'rm -rf {WORK}')
        raise SystemExit('No picture: ' + (text or 'the headset gave no reason')
                         + ('\nIR pictures need Full-res setup.' if mode == 'ir' else ''))
    out.mkdir(parents=True, exist_ok=True)
    stamp = datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
    for name in names:
        eye, size = name[:-4].split('-')[-2:]
        if options.eye not in ('both', eye):
            continue
        if mode == 'ir':  # the front cameras sit turned: saved upright
            size = 'x'.join(reversed(size.split('x')))
        local = out / f'{stamp}-{mode}-{eye}-{size}.png'
        headset.pull(f'{WORK}/{name}', local)
        if mode == 'ir':
            turn_upright(local)
        print(f'  {local}')
    headset.shell(f'rm -rf {WORK}')


if __name__ == '__main__':
    try:
        main()
    except subprocess.TimeoutExpired as error:
        sys.exit(f'adb timed out: {error}')
