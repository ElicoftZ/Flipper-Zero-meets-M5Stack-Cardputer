import json, subprocess, sys

cc = json.load(open('build_cardputer_adv/compile_commands.json'))
entry = [x for x in cc if x['file'].replace('\\', '/').endswith('furi_hal/furi_hal_display.c')][0]

# No token in this command contains a space, so a plain split is faithful.
# The only escapes are \" inside -D values, which gcc must see as quotes.
argv = []
for tok in entry['command'].split():
    if tok.startswith('-D'):
        tok = tok.replace('\\"', '"')
    argv.append(tok)

out = []
skip = False
for a in argv:
    if skip:
        skip = False
        continue
    if a == '-o':
        skip = True
        continue
    if a == '-c':
        continue
    out.append(a)

out[-1] = 'components/furi_hal/furi_hal_display_qemu.c'
out += ['-DFLIPPER_QEMU_DISPLAY', '-fsyntax-only']

r = subprocess.run(out)
print('EXIT', r.returncode)
sys.exit(r.returncode)
