#!/usr/bin/env python3
"""Pictures of one eye's cameras at both resolutions, for comparing them, onto this PC.

  ir-512x640.png        front (IR) camera, the stock size the trackers get
  ir-1024x1280.png      front (IR) camera, full size (Full-res setup)
                        (the IR pictures are turned upright: the cameras sit turned)
  colour-2328x1748.png  colour camera, the stock mode
  colour-4160x3120.png  colour camera, full size, as the colour decoder shows it
                        with the app's current settings (texture, denoise, ...)
  colour-*-input.png    (--input) the camera image the decoder starts from:
                        2328x1748 in the new mode, 4160x3120 (pink) in the old one
  *-scaled-to-*.png     the stock picture enlarged to the full size
  *-side-by-side.png    stock left, full size right

--mode new is the app's "Full-size colour, NEW" (colour from the camera chip),
--mode old its "Full-size colour, OLD" (colour worked out by the GPU). Without
--mode the one that is running is used, or the new one if none is.

The headset needs root (Singularity) and the Quest IR app's helpers in
/dev/quest3-ir-session/headset (press one of the app's full-size colour buttons
once after a reboot). The script runs Full-res setup and starts full-size colour
when they are not running; the colour pictures switch the colour cameras to the
stock mode and back. Each switch restarts the sensors: the view is dark for about
a minute. Keep the headset still.

  python tools/quest_pictures.py [--eye left|right] [--mode new|old] [--input] [--out DIR]

The headset is the --serial one, QUEST3_ADB_SERIAL, the Quest 3 adb already sees,
or the one used last time.
"""
import argparse
import datetime
import os
import subprocess
import sys
import time
from pathlib import Path

BASE = '/dev/quest3-ir-session/headset'
WORK = '/dev/quest3-ir-session/pc'
BUILD = Path(__file__).resolve().parent.parent / 'build' / 'headset'
LAST = Path(os.environ.get('LOCALAPPDATA', Path.home() / '.cache')) / 'quest3-ir' / 'pictures-serial.txt'
HELPERS = ['ir-headset', 'irshot', 'ir1280.sh', 'libgammashim.so', 'ir-rawcolour']


class Headset:
    def __init__(self, serial):
        self.serial = serial

    def shell(self, command, timeout=900):
        result = subprocess.run(['adb', '-s', self.serial, 'shell', command], capture_output=True, text=True,
                                encoding='utf-8', errors='replace', timeout=timeout)
        return result.returncode, result.stdout.strip()

    def pull(self, remote, local):
        subprocess.run(['adb', '-s', self.serial, 'pull', remote, str(local)], check=True, capture_output=True, timeout=300)

    def decoder_state(self):
        _, out = self.shell(f'{BASE}/ir-headset --status 2>/dev/null')
        marker = '"status":"'
        return out[out.find(marker) + len(marker):].split('"')[0] if marker in out else ''

    def stop_decoder(self):
        self.shell(f'{BASE}/ir-headset --stop >/dev/null 2>&1')
        for _ in range(60):
            if self.decoder_state().startswith('stopped'):
                return
            time.sleep(0.5)

    def start_colour(self, mode):
        """Full-size colour (the app's full-size colour buttons): colour-chip, colour-raw or colour-full."""
        flags = {'colour-chip': ' --raw --chip', 'colour-raw': ' --raw', 'colour-full': ''}[mode]
        code, out = self.shell(f'sh {BASE}/ir1280.sh {mode}')
        say(out)
        if code:
            raise SystemExit('Full-size colour could not start')
        self.shell(f'setsid sh -c "TMPDIR={BASE} {BASE}/ir-headset --colour{flags} '
                   f'>{BASE}/controller.log 2>&1" </dev/null >/dev/null 2>&1 &')
        for _ in range(120):
            if self.decoder_state() == 'colour active':
                return
            time.sleep(1)
        raise SystemExit('The colour decoder did not start (see ' + BASE + '/controller.log)')


def find_headset(wanted):
    """The adb serial to use (see the end of the module's help)."""
    wanted = wanted or os.environ.get('QUEST3_ADB_SERIAL')
    if wanted:
        return wanted
    listing = subprocess.run(['adb', 'devices'], capture_output=True, text=True, timeout=30).stdout
    ready = [line.split()[0] for line in listing.splitlines()[1:] if line.split()[1:2] == ['device']]
    quests = []
    for serial in ready:
        product = subprocess.run(['adb', '-s', serial, 'shell', 'getprop ro.product.device'], capture_output=True, text=True, timeout=30)
        if product.stdout.strip() == 'eureka':
            quests.append(serial)
    last = LAST.read_text(encoding='utf-8').strip() if LAST.is_file() else ''
    if last in quests or (last and not quests):
        return last
    if not quests:
        raise SystemExit('No Quest 3 found: connect it with adb, or give --serial IP:PORT')
    return quests[0]


def connect(serial):
    """The headset with a root shell and the app's helpers in place."""
    serial = find_headset(serial)
    headset = Headset(serial)

    if ':' in serial:
        subprocess.run(['adb', 'connect', serial], capture_output=True, timeout=30)
    code, uid = headset.shell('id -u', timeout=30)
    if code or uid != '0':
        raise SystemExit(f'No root adb shell on {serial}: press Root Now in Singularity')
    LAST.parent.mkdir(parents=True, exist_ok=True)
    LAST.write_text(serial, encoding='utf-8')
    # The app stages its helpers when a button needs them; missing ones come from this
    # repository's build (tools/build_headset.py).
    for name in HELPERS:
        code, _ = headset.shell(f'[ -f {BASE}/{name} ]')
        if not code:
            continue
        if not (BUILD / name).is_file():
            raise SystemExit(f'{BASE}/{name} is missing: press Full-res setup and a full-size colour button in the app once')
        headset.shell(f'mkdir -p {BASE} && chmod 700 {BASE}')
        subprocess.run(['adb', '-s', serial, 'push', str(BUILD / name), f'{BASE}/{name}'], check=True,
                       capture_output=True, timeout=300)
        headset.shell(f'chmod {"644" if name.endswith(".so") or name.endswith(".sh") else "700"} {BASE}/{name}')
        print(f'Copied {name} to the headset')
    return headset


def turn_upright(path):
    """The front (IR) cameras are mounted turned by 90 degrees (both the same way):
    their frames have the top of the scene on the left. Turn the picture clockwise."""
    try:
        from PIL import Image
    except ImportError:
        print(f'  (pip install pillow to turn {path.name} upright)')
        return
    with Image.open(path) as image:
        turned = image.transpose(Image.Transpose.ROTATE_270)
    turned.save(path)


def label(image, text):
    """`text` in a dark band at the top left of `image` (changed in place)."""
    from PIL import ImageDraw, ImageFont
    size = max(18, image.height // 28)
    try:
        font = ImageFont.truetype('arial.ttf', size)
    except OSError:
        font = ImageFont.load_default(size=size)
    draw = ImageDraw.Draw(image)
    left, top, right, bottom = draw.textbbox((0, 0), text, font=font)
    pad = size // 3
    draw.rectangle((0, 0, right + 2 * pad, bottom + 2 * pad), fill='black' if image.mode == 'L' else (0, 0, 0))
    draw.text((pad, pad), text, fill='white' if image.mode == 'L' else (255, 255, 255), font=font)


def side_by_side(left, right, path):
    both = Image_new(left.mode, (left.width + right.width, max(left.height, right.height)))
    both.paste(left, (0, 0))
    both.paste(right, (left.width, 0))
    both.save(path)


def Image_new(mode, size):
    from PIL import Image
    return Image.new(mode, size)


def finish(out, eye, mode):
    """Labels every picture; scales the stock-size pictures to the full-size ones' size
    (nearest pixel, so their own pixels show) and puts each pair side by side."""
    try:
        from PIL import Image
    except ImportError:
        print('  (pip install pillow for labels and the side-by-side pictures)')
        return
    pairs = []
    for kind in ('ir', 'colour'):
        files = sorted(p for p in out.glob(f'{kind}-*.png') if '-input' not in p.name and 'side-by-side' not in p.name
                       and 'scaled' not in p.name)
        if len(files) != 2:
            continue
        sizes = [tuple(int(v) for v in f.stem.split('-')[1].split('x')) for f in files]
        small, large = (files[0], files[1]) if sizes[0][0] < sizes[1][0] else (files[1], files[0])
        pairs.append((kind, small, large))
    names = {'ir': 'IR', 'colour': 'colour'}
    for kind, small, large in pairs:
        with Image.open(small) as a, Image.open(large) as b:
            a.load(); b.load()
            stock = f'{eye} {names[kind]}, stock {small.stem.split("-")[1]}'
            full = f'{eye} {names[kind]}, full size{f" ({mode})" if kind == "colour" else ""} {large.stem.split("-")[1]}'
            scaled = a.resize(b.size, Image.Resampling.NEAREST)
            label(scaled, stock + f' scaled to {b.width}x{b.height}')
            scaled.save(out / f'{kind}-{small.stem.split("-")[1]}-scaled-to-{b.width}x{b.height}.png')
            labelled_large = b.copy(); label(labelled_large, full)
            side_by_side(scaled, labelled_large, out / f'{kind}-side-by-side.png')
            label(a, stock); a.save(small)
            labelled_large.save(large)
    for path in list(out.glob('colour-*-input.png')):
        with Image.open(path) as image:
            image.load()
            label(image, f'{eye} colour, camera image before decoding {path.stem.split("-")[1]}')
            image.save(path)


def say(text):
    for line in text.splitlines():
        if line.strip():
            print('  ' + line.strip())


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--eye', choices=['left', 'right'], default='left')
    parser.add_argument('--mode', choices=['new', 'old'], help='full-size colour version (default: the running one, else new)')
    parser.add_argument('--input', action='store_true', help='also the colour camera image before decoding')
    parser.add_argument('--serial', help='adb serial or IP:PORT of the headset')
    parser.add_argument('--out', help='folder on this PC (default: Pictures/QuestIR-compare/<time>-<eye>)')
    options = parser.parse_args()
    stamp = datetime.datetime.now().strftime('%Y%m%d-%H%M%S')
    out = Path(options.out) if options.out else Path.home() / 'Pictures' / 'QuestIR-compare' / f'{stamp}-{options.eye}'
    headset = connect(options.serial)
    _, status = headset.shell(f'{BASE}/ir-headset --status 2>/dev/null')
    if not headset.decoder_state().startswith('stopped') and '"mode":"colour"' not in status:
        raise SystemExit('IR passthrough is running: stop it in the app first')
    # The cameras stream only while the headset counts as worn and awake.
    headset.shell('am broadcast -a com.oculus.vrpowermanager.prox_close >/dev/null; input keyevent KEYCODE_WAKEUP')
    headset.shell(f'rm -rf {WORK}; mkdir -p {WORK}')

    # Front (IR) cameras: one frame at both sizes. Full-size frames need Full-res setup.
    code, _ = headset.shell('[ -f /dev/quest3-ir-session/full/index.bin ]')
    if code:
        print('Full-res setup (front cameras at 1280x1024; the view is dark for about a minute)...')
        headset.stop_decoder()
        code, text = headset.shell(f'sh {BASE}/ir1280.sh setup')
        say(text)
        if code:
            raise SystemExit('Full-res setup failed')
        time.sleep(3)
    print(f'IR pictures ({options.eye} camera)...')
    for attempt in range(5):
        code, text = headset.shell(f'{BASE}/irshot {WORK} {options.eye}')
        if not code:
            break
        time.sleep(2)
    else:
        raise SystemExit('IR pictures failed: ' + text)
    ir_files = [line for line in text.splitlines() if line.endswith('.png')]

    # Colour cameras: full size (decoded) and the stock mode.
    cameras = headset.shell(f'sh {BASE}/ir1280.sh status')[1]
    running = 'new' if 'chip colour: on' in cameras else 'old' if 'raw colour frames: on' in cameras else ''
    version = options.mode or running or 'new'
    mode = {'new': 'colour-chip', 'old': 'colour-raw'}[version]
    if headset.decoder_state() != 'colour active' or version != running:
        print('Starting full-size colour (the view is dark for about a minute)...')
        headset.stop_decoder()
        headset.start_colour(mode)
        time.sleep(5)  # let the first images settle (white balance)
    print(f'Colour pictures ({version} version): full size, then the stock mode and back (dark for about a minute each way)...')
    code, text = headset.shell(f'sh {BASE}/ir1280.sh compare-pictures {WORK}' + (' input' if options.input else ''))
    say(text)
    if code:
        raise SystemExit('Colour pictures failed')
    _, listing = headset.shell(f'ls {WORK}')

    out.mkdir(parents=True, exist_ok=True)
    names = {}
    for path in ir_files:
        size = path.rsplit('-', 1)[-1]
        if size == 'compare.png':
            continue
        width, height = size[:-4].split('x')
        names[path] = f'ir-{height}x{width}.png'  # turned upright
    for name in listing.split():
        if name.startswith('QuestColour-') and f'-{options.eye}-' in name:
            size = name.rsplit('-', 1)[-1]
            names[f'{WORK}/{name}'] = 'colour-' + size.replace('.png', '-input.png' if '_input-' in name else '.png')
    for remote, local in names.items():
        headset.pull(remote, out / local)
        if local.startswith('ir-'):
            turn_upright(out / local)
    headset.shell(f'rm -rf {WORK}')
    finish(out, options.eye, version)
    print(f'Saved to {out}:')
    for path in sorted(out.iterdir()):
        print('  ' + path.name)


if __name__ == '__main__':
    try:
        main()
    except subprocess.TimeoutExpired as error:
        sys.exit(f'adb timed out: {error}')
