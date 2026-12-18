#!/usr/bin/env python3
"""Generate the host units that compile the REAL NFC firmware sources.

The harness does not re-implement the code under test.  This script copies the
real translation units into tests/host/build/ and rewrites *only* two things:

  * the #include lines are replaced by the host shim, and
  * nfc_protocol_support.c is sliced down to the read-scene handlers, because
    compiling the whole protocol-support dispatcher would drag every protocol
    plugin into the host build.

Every emitted line carries a #line directive pointing back at the real file, so
a failure printed by the tracker names the real firmware file and line.

Usage:
    python gen_nfc_dict_units.py [--inject-stale-poller] [--out DIR]

--inject-stale-poller neutralises, in the *generated copy* of
nfc_protocol_support.c, the two "instance->poller = NULL; s_chrd.pn532_started
= false;" pairs that the read scene executes after freeing its poller.  The
firmware sources are never touched; the injected run exists to prove that the
harness still catches a regression of that exact defect (the Read -> Crack crash:
the dictionary-attack scene stops and frees the handle the read scene left
dangling).
"""

import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(os.path.dirname(HERE))

DICT_ATTACK = "applications/main/nfc/scenes/nfc_scene_mf_classic_dict_attack.c"
READ_SCENE = "applications/main/nfc/scenes/nfc_scene_read.c"
MF_CLASSIC = "applications/main/nfc/helpers/protocol_support/mf_classic/mf_classic.c"
PROTO_SUPPORT = "applications/main/nfc/helpers/protocol_support/nfc_protocol_support.c"
NFC_DIAG = "applications/main/nfc/helpers/nfc_diag.c"


def read(rel):
    path = os.path.join(ROOT, rel.replace("/", os.sep))
    with open(path, "r", encoding="utf-8", newline="") as handle:
        return handle.read().replace("\r\n", "\n").split("\n")


def line_of(text, needle, start=0):
    pos = text.find(needle, start)
    if pos < 0:
        raise SystemExit("marker not found: %r" % needle)
    return text.count("\n", 0, pos)


def strip_includes(lines):
    """Return (first_code_line_index, body_without_include_lines)."""
    out = []
    first = None
    for index, line in enumerate(lines):
        if line.lstrip().startswith("#include"):
            out.append("")
            continue
        if first is None and line.strip():
            first = index
        out.append(line)
    if first is None:
        raise SystemExit("file has no code")
    return first, out


def emit_full(rel, handle, msvc_rewrites=None, text_rewrites=None):
    lines = read(rel)
    first, body = strip_includes(lines)
    if msvc_rewrites:
        for index, line in enumerate(body):
            for needle, replacement in msvc_rewrites:
                if needle in line:
                    body[index] = line.replace(needle, replacement)
                    print("  MSVC portability rewrite in %s:%d: %s -> %s" %
                          (rel, index + 1, needle.strip(), replacement.strip()))
    text = "\n".join(body[first:])
    if text_rewrites:
        for needle, replacement, why in text_rewrites:
            if needle not in text:
                raise SystemExit("injection marker not found in %s: %r" % (rel, needle))
            sites = text.count(needle)
            text = text.replace(needle, replacement)
            print("  REGRESSION INJECTION in %s: %s at %d site(s)" % (rel, why, sites))
    handle.write('#line %d "%s"\n' % (first + 1, rel))
    handle.write(text)
    handle.write("\n")


# MSVC has no VLAs.  The only one in these units is
#   uint8_t key_with_idx[dict->key_size];        (dict attack, line 265)
# where dict->key_size was assigned sizeof(MfClassicKey) + 1 fifteen lines above
# (line 245).  The fixed-size spelling is the same array the firmware allocates;
# a mismatch would still be caught by keys_dict_get_next_key()'s own
# furi_check(instance->key_size == key_size) (integration in keys_dict.c:187).
MSVC_VLA_REWRITES = [
    ("uint8_t key_with_idx[dict->key_size];",
     "uint8_t key_with_idx[sizeof(MfClassicKey) + 1];"),
]


class Scanner:
    """Minimal C scanner: skip comments, strings and char literals."""

    def __init__(self, text):
        self.text = text

    def find_body_brace(self, start):
        i = start
        n = len(self.text)
        while i < n:
            ch = self.text[i]
            if ch == "/" and i + 1 < n and self.text[i + 1] == "/":
                i = self.text.find("\n", i)
                if i < 0:
                    return None
            elif ch == "/" and i + 1 < n and self.text[i + 1] == "*":
                i = self.text.find("*/", i + 2)
                if i < 0:
                    return None
                i += 2
            elif ch in "\"'":
                quote = ch
                i += 1
                while i < n:
                    if self.text[i] == "\\":
                        i += 2
                        continue
                    if self.text[i] == quote:
                        i += 1
                        break
                    i += 1
            elif ch == ";":
                return None
            elif ch == "{":
                return i
            else:
                i += 1
        return None

    def match_brace(self, brace):
        depth = 0
        i = brace
        n = len(self.text)
        while i < n:
            ch = self.text[i]
            if ch == "/" and i + 1 < n and self.text[i + 1] == "/":
                i = self.text.find("\n", i)
                if i < 0:
                    return None
            elif ch == "/" and i + 1 < n and self.text[i + 1] == "*":
                i = self.text.find("*/", i + 2)
                if i < 0:
                    return None
                i += 2
            elif ch in "\"'":
                quote = ch
                i += 1
                while i < n:
                    if self.text[i] == "\\":
                        i += 2
                        continue
                    if self.text[i] == quote:
                        i += 1
                        break
                    i += 1
            elif ch == "{":
                depth += 1
                i += 1
            elif ch == "}":
                depth -= 1
                i += 1
                if depth == 0:
                    return i
            else:
                i += 1
        return None


def find_definition(text, name):
    """Return (start, end, brace) for the definition of ``name``.

    ``start`` is the beginning of the whole declaration, not the line that holds
    the name: several firmware functions put the return type on the previous
    line (``static bool\\n    f(...)``), and starting at the name would drop the
    return type and shift every reported line.
    """
    scanner = Scanner(text)
    search = 0
    while True:
        pos = text.find(name, search)
        if pos < 0:
            raise SystemExit("definition not found: %s" % name)
        before = text[pos - 1] if pos > 0 else "\n"
        after = text[pos + len(name)] if pos + len(name) < len(text) else "\n"
        if (before.isalnum() or before == "_") or (after.isalnum() or after == "_"):
            search = pos + 1
            continue
        cursor = pos + len(name)
        while cursor < len(text) and text[cursor] in " \t\r\n":
            cursor += 1
        if cursor >= len(text) or text[cursor] != "(":
            search = pos + 1
            continue
        brace = scanner.find_body_brace(cursor)
        if brace is None:
            search = pos + 1
            continue
        end = scanner.match_brace(brace)
        if end is None:
            raise SystemExit("unbalanced braces in %s" % name)
        line_end = text.find("\n", end)
        if line_end < 0:
            line_end = len(text)
        # Declarations end at the previous ';', '}' or blank line.
        boundary = max(
            text.rfind(";", 0, pos),
            text.rfind("}", 0, pos),
            text.rfind("\n\n", 0, pos),
        )
        start = text.rfind("\n", 0, boundary + 1) + 1
        while start < pos and text[start] in " \t\r\n":
            start += 1
        return start, line_end, brace


def prototype(text, start, brace):
    sig = text[start:brace]
    sig = " ".join(sig.split())
    return sig + ";"


def emit_functions(rel, names, handle, patch=None):
    lines = read(rel)
    text = "\n".join(lines)
    protos = []
    blocks = []
    for name in names:
        start, end, brace = find_definition(text, name)
        start_line = text.count("\n", 0, start) + 1
        body = text[start:end]
        if patch and name in patch:
            body = patch[name](body)
        blocks.append('#line %d "%s"\n%s\n' % (start_line, rel, body))
        protos.append(prototype(text, start, brace))
    return protos, blocks


def emit_region(rel, start_needle, end_needle, handle):
    lines = read(rel)
    text = "\n".join(lines)
    start = text.find(start_needle)
    if start < 0:
        raise SystemExit("region start not found in %s: %r" % (rel, start_needle))
    start = text.rfind("\n", 0, start) + 1
    end = text.find(end_needle, start)
    if end < 0:
        raise SystemExit("region end not found in %s: %r" % (rel, end_needle))
    end = text.find("\n", end)
    if end < 0:
        end = len(text)
    start_line = text.count("\n", 0, start) + 1
    handle.write('#line %d "%s"\n' % (start_line, rel))
    handle.write(text[start:end])
    handle.write("\n")


GLUE_HEADER = """/* Generated by tests/host/gen_nfc_dict_units.py -- do not edit.
 *
 * Shared glue: the read-scene handlers are static in the real file, so the
 * scene table that dispatches to them is reproduced here exactly as the real
 * nfc_protocol_support_scenes[] declares it (nfc_protocol_support.c:1803-1807).
 */
"""


def emit_read_unit(path, inject_stale_poller):
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(GLUE_HEADER)
        handle.write('#include "nfc_host_shim.h"\n\n')

        read_funcs = [
            "nfc_protocol_support_read_tick_cb",
            "nfc_protocol_support_read_timer_stop",
            "nfc_protocol_support_read_timer_start",
            "nfc_protocol_support_read_start_pn532",
            "nfc_protocol_support_scene_read_on_enter",
            "nfc_protocol_support_scene_read_on_event",
            "nfc_protocol_support_scene_read_on_exit",
            "nfc_protocol_support_on_enter",
            "nfc_protocol_support_on_event",
            "nfc_protocol_support_on_exit",
        ]

        patch = None
        if inject_stale_poller:
            def inject(body):
                anchor = (
                    "            instance->poller = NULL;\n"
                    "            s_chrd.pn532_started = false;\n"
                )
                neutral = "            ;\n            ;\n"
                out = []
                index = 0
                injected = 0
                while True:
                    pos = body.find(anchor, index)
                    if pos < 0:
                        out.append(body[index:])
                        break
                    out.append(body[index:pos])
                    after = body[pos + len(anchor):].split("\n")[:3]
                    # Only the two branches that hand control to the next scene:
                    # the Success branch notifies and leaves for ReadSuccess, the
                    # Incomplete branch leaves for the dictionary attack.  The
                    # Back branch already resets the handle in the same shape and
                    # is left alone so the injection stays minimal.
                    if any("notification_message" in line for line in after) or any(
                            "Skip nfc_supported_cards_read" in line for line in after):
                        out.append(neutral)
                        injected += 1
                    else:
                        out.append(anchor)
                    index = pos + len(anchor)
                if injected != 2:
                    raise SystemExit(
                        "injection matched %d sites, expected 2" % injected)
                print("  REGRESSION INJECTION: nfc_protocol_support.c -- the "
                      "\"instance->poller = NULL; s_chrd.pn532_started = false;\" "
                      "reset after the read-scene free is neutralised at %d sites "
                      "(PollerSuccess, PollerIncomplete)" % injected)
                return "".join(out)

            patch = {"nfc_protocol_support_scene_read_on_event": inject}

        protos, blocks = emit_functions(PROTO_SUPPORT, read_funcs, None, patch=patch)
        for proto in protos:
            handle.write(proto + "\n")
        handle.write(
            "\nstatic const NfcProtocolSupportCommonSceneBase "
            "nfc_protocol_support_scenes[NfcProtocolSupportSceneCount] = {\n"
            "    [NfcProtocolSupportSceneRead] = {\n"
            "        .on_enter = nfc_protocol_support_scene_read_on_enter,\n"
            "        .on_event = nfc_protocol_support_scene_read_on_event,\n"
            "        .on_exit = nfc_protocol_support_scene_read_on_exit,\n"
            "    },\n};\n\n")
        handle.write(
            "NfcProtocolSupportBase* nfc_protocol_support_get("
            "NfcProtocol protocol, NfcApp* instance) {\n"
            "    UNUSED(protocol);\n    UNUSED(instance);\n"
            "    return (NfcProtocolSupportBase*)(void*)&nfc_protocol_support_mf_classic;\n}\n\n")

        # The chameleon read backend state the read handler touches.
        handle.write("/* the Chameleon read backend state, nfc_protocol_support.c:324-332 */\n")
        emit_region(
            PROTO_SUPPORT,
            "typedef struct {\n    FuriThread* thread;\n",
            "static NfcChamRead s_chrd;",
            handle)
        handle.write("\n")
        handle.write("/* the read-scene watchdog state, nfc_protocol_support.c:399-412 */\n")
        emit_region(PROTO_SUPPORT, "#define NFC_READ_TICK_MS", "static uint32_t s_read_fail_deadline_ms = 0;", handle)
        handle.write("\n")

        for block in blocks:
            handle.write(block)
            handle.write("\n")

        # The real scene unit and the real MIFARE Classic plugin.
        emit_full(READ_SCENE, handle)
        handle.write("\n")
        emit_full(MF_CLASSIC, handle)


def emit_attack_unit(path):
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write('#include "nfc_host_shim.h"\n\n')
        emit_full(DICT_ATTACK, handle, MSVC_VLA_REWRITES)


def emit_diag_unit(path, inject_no_wupa):
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write('#include "nfc_host_shim.h"\n\n')
        rewrites = None
        if inject_no_wupa:
            # The probe's HALT fallback is the WUPA retry (nfc_diag.c:170-186).
            # Sending REQA there instead is exactly the pre-fix probe, and it is
            # also what the PN532 backend does with any short frame
            # (components/furi_hal/furi_hal_nfc.c:3468).
            rewrites = [(
                "FuriHalNfcaShortFrameAllReq",
                "FuriHalNfcaShortFrameSensReq",
                "the HALT fallback now re-sends REQA instead of WUPA")]
        emit_full(NFC_DIAG, handle, text_rewrites=rewrites)


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument(
        "--inject-stale-poller",
        action="store_true",
        help="neutralise the poller-handle reset in the generated copy, to show "
             "that the harness catches that regression",
    )
    parser.add_argument(
        "--inject-no-wupa",
        action="store_true",
        help="send REQA instead of the WUPA retry in the generated copy of "
             "nfc_diag.c, to show that the harness catches the HALTed-tag "
             "regression the field report describes",
    )
    parser.add_argument("--out", default=os.path.join(HERE, "build"))
    args = parser.parse_args()

    out = args.out
    os.makedirs(out, exist_ok=True)
    emit_read_unit(os.path.join(out, "units_read.c"), args.inject_stale_poller)
    emit_attack_unit(os.path.join(out, "units_attack.c"))
    emit_diag_unit(os.path.join(out, "units_diag.c"), args.inject_no_wupa)
    flags = ""
    if args.inject_stale_poller:
        flags += " (STALE-POLLER INJECTION)"
    if args.inject_no_wupa:
        flags += " (NO-WUPA INJECTION)"
    print("generated units in %s%s" % (out, flags))
    return 0


if __name__ == "__main__":
    sys.exit(main())
