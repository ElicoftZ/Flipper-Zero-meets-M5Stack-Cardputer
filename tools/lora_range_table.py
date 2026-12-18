#!/usr/bin/env python3
"""Read the Range table straight out of subghz_lora.c and print it.

The engine does the budget and the lookup with integers, so this mirrors that
code exactly: parse the four preset rows, the sensitivity table and the reach
table out of the source, then print preset -> SF/BW/PA/LDRO -> budget -> reach.
"""
import re

PATH = "applications/main/subghz/subghz_lora.c"
source = open(PATH, encoding="utf-8").read()

sensitivity = []
block = re.search(r"lora_sensitivity_dbm\[6\]\[3\] = \{(.*?)\};", source, re.S).group(1)
for row in re.findall(r"\{([^{}]*)\}", block):
    sensitivity.append([int(v) for v in row.split(",")])

reach = []
block = re.search(r"lora_reach_m\[[^\]]+\] = \{(.*?)\};", source, re.S).group(1)
reach = [int(v) for v in block.replace("\n", " ").split(",") if v.strip()]

presets = []
block = re.search(r"lora_range\[\] = \{(.*?)\};", source, re.S).group(1)
for name, sf, bw, pwr in re.findall(r'\{"(\w+)", (\d+), (\d+), (\d+)\}', block):
    presets.append((name, name[:3], int(sf), int(bw), int(pwr)))

spreading = [7, 8, 9, 10, 11, 12]
bandwidth = [125, 250, 500]
power = [-9, 5, 14, 22]
lb_min, lb_max = 100, 160

print("preset  field      SF   BW    PWR  sym_us  LDRO  budget  reach")
for name, short, sf, bw, pwr in presets:
    symbol_us = (1 << spreading[sf]) * 1000 // bandwidth[bw]
    ldro = symbol_us > 16000
    budget = power[pwr] - sensitivity[sf][bw]
    budget = min(max(budget, lb_min), lb_max)
    metres = reach[budget - lb_min]
    dist = "%dm" % metres if metres < 1000 else "%d.%dkm" % (metres // 1000, metres % 1000 // 100)
    print(
        "%-7s %-10s %-4d %-5d %+3d  %-7d %-5s %-7d %s"
        % (name, "SF%d BW%d" % (spreading[sf], bandwidth[bw]), spreading[sf], bandwidth[bw],
           power[pwr], symbol_us, "on" if ldro else "off", budget, dist)
    )
    label = "RNG [%s] %s est" % (name, dist)
    print("        screen: %-28s (%d chars)" % (label, len(label)))
