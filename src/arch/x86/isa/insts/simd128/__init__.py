# Copyright (c) 2007 The Hewlett-Packard Development Company
# All rights reserved.
#
# The license below extends only to copyright in the software and shall
# not be construed as granting a license to any other intellectual
# property including but not limited to intellectual property relating
# to a hardware implementation of the functionality of the software
# licensed hereunder.  You may use the software subject to the license
# terms below provided that you ensure that this notice is replicated
# unmodified and in its entirety in all distributions of the software,
# modified or unmodified, in source code or in binary form.
#
# Redistribution and use in source and binary forms, with or without
# modification, are permitted provided that the following conditions are
# met: redistributions of source code must retain the above copyright
# notice, this list of conditions and the following disclaimer;
# redistributions in binary form must reproduce the above copyright
# notice, this list of conditions and the following disclaimer in the
# documentation and/or other materials provided with the distribution;
# neither the name of the copyright holders nor the names of its
# contributors may be used to endorse or promote products derived from
# this software without specific prior written permission.
#
# THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
# "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
# LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR
# A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT
# OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL,
# SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT
# LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE,
# DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY
# THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
# (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
# OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

categories = ["integer", "floating_point"]

microcode = """
# SSE instructions
"""
for category in categories:
    exec(f"from . import {category} as cat")
    microcode += cat.microcode

from .. import ssse3

microcode += ssse3.macroops(xmm=True)

for instruction in ('PCMPESTRI', 'PCMPESTRM', 'PCMPISTRI', 'PCMPISTRM'):
    for form in ('XMM', 'M', 'P'):
        source = 'xmmlm, xmmhm'
        body = []
        if form != 'XMM':
            load = 'ldfpxmmrip' if form == 'P' else 'ldfpxmm'
            addr = 'riprel' if form == 'P' else 'sib'
            body.append(f'{load} (ufp1, ufp2), seg, {addr}, disp')
            source = 'ufp1, ufp2'
        body.append(f'{instruction.lower()} xmml, xmmh, {source}, '
                    'size=1, ext="IMMEDIATE & 0xff"')
        microcode += (f'def macroop {instruction}_XMM_{form}_I {{\n    '
                      + '\n    '.join(body) + '\n};\n')

for instruction in ('SHA1MSG1', 'SHA1MSG2', 'SHA1NEXTE', 'SHA1RNDS4',
                    'SHA256MSG1', 'SHA256MSG2', 'SHA256RNDS2'):
    for form in ('XMM', 'M', 'P'):
        source = 'xmmlm, xmmhm'
        body = []
        if form != 'XMM':
            load = 'ldfpxmmalignedrip' if form == 'P' else 'ldfpxmmaligned'
            addr = 'riprel' if form == 'P' else 'sib'
            body.append(f'{load} (ufp1, ufp2), seg, {addr}, disp')
            source = 'ufp1, ufp2'
        imm = '_I' if instruction == 'SHA1RNDS4' else ''
        ext = ', ext="IMMEDIATE & 3"' if imm else ''
        body.append(f'{instruction.lower()} xmml, xmmh, xmml, xmmh, '
                    f'{source}, size=4{ext}')
        microcode += (f'def macroop {instruction}_XMM_{form}{imm} {{\n    '
                      + '\n    '.join(body) + '\n};\n')

# Legacy AES, carry-less multiply and GFNI use 128-bit operands. A memory
# source completes one full-width aligned load before the transform.
for _op in ("AESENC", "AESDEC", "AESENCLAST", "AESDECLAST", "AESIMC",
            "AESKEYGENASSIST", "PCLMULQDQ", "GF2P8AFFINEQB",
            "GF2P8AFFINEINVQB", "GF2P8MULB"):
    _imm = _op in ("AESKEYGENASSIST", "PCLMULQDQ", "GF2P8AFFINEQB",
                   "GF2P8AFFINEINVQB")
    for _form in ("XMM", "M", "P"):
        _body = []
        _source = "xmmlm, xmmhm"
        if _form != "XMM":
            _load = "ldfpxmmalignedrip" if _form == "P" else "ldfpxmmaligned"
            _address = "riprel" if _form == "P" else "sib"
            _body.append(f"{_load} (ufp1, ufp2), seg, {_address}, disp")
            _source = "ufp1, ufp2"
        _inputs = "" if _op in ("AESIMC", "AESKEYGENASSIST") else "xmml, xmmh, "
        _ext = ', ext="IMMEDIATE & 0xff"' if _imm else ""
        _body.append(f"{_op.lower()} xmml, xmmh, {_inputs}{_source}, size=8{_ext}")
        _name = f"{_op}_XMM_{_form}" + ("_I" if _imm else "")
        microcode += f"def macroop {_name} {{\n    " + "\n    ".join(_body) + "\n};\n"

# Full-width lane-independent SSE operations have one execution record.
# Memory operands retain a separate load record and share allocation where
# Golden Cove supports load-operation fusion. Shuffle keeps its own two slots.
import re

_families = {
    **{f"PADD{suffix}": ("mxmmaddi", size, 0)
       for suffix, size in (("B", 1), ("W", 2), ("D", 4), ("Q", 8))},
    **{f"PCMPEQ{suffix}": ("mxmmcmpi2r", size, 0)
       for suffix, size in (("B", 1), ("W", 2), ("D", 4))},
    **{f"PCMPGT{suffix}": ("mxmmcmpi2r", size, 2)
       for suffix, size in (("B", 1), ("W", 2), ("D", 4), ("Q", 8))},
    **{f"{family}{suffix}": (op, size, '"2 |" + Signed')
       for family, op in (("PADDS", "mxmmaddi"), ("PSUBS", "mxmmsubi"))
       for suffix, size in (("B", 1), ("W", 2))},
    **{f"{family}{suffix}": (op, size, 2)
       for family, op in (("PADDUS", "mxmmaddi"), ("PSUBUS", "mxmmsubi"))
       for suffix, size in (("B", 1), ("W", 2))},
    **{f"{family}S{suffix}": (op, size, "Signed")
       for family, op in (("PMIN", "mxmmmini"), ("PMAX", "mxmmmaxi"))
       for suffix, size in (("B", 1), ("W", 2), ("D", 4))},
    **{f"{family}U{suffix}": (op, size, 0)
       for family, op in (("PMIN", "mxmmmini"), ("PMAX", "mxmmmaxi"))
       for suffix, size in (("B", 1), ("W", 2), ("D", 4))},
    "PAVGB": ("mxmmavg", 1, 0),
    "PAVGW": ("mxmmavg", 2, 0),
    "PSADBW": ("mxmmsad", 1, 0),
    "PMULLW": ("mxmmmuli", 2, 0),
    "PMULHW": ("mxmmmuli", 2, 'Signed + "|" + MultHi'),
    "PMULHUW": ("mxmmmuli", 2, "MultHi"),
    "PMULUDQ": ("mxmmmuli", 4, "Scalar"),
}


def _full_width(match):
    name, body = match.group(1), match.group(2)
    parts = name.split("_")
    family, form = parts[0], parts[-1]
    if family not in _families:
        return match.group(0)
    op, size, ext = _families[family]
    sizes = ({"PMULUDQ": "srcSize=4, destSize=8",
              "PSADBW": "srcSize=1, destSize=2"}.get(family, f"size={size}"))
    if form == "XMM":
        body = f"{op} xmml, xmmh, xmml, xmmh, xmmlm, xmmhm, {sizes}, ext={ext}"
    else:
        load = "ldfpxmmrip" if form == "P" else "ldfpxmm"
        address = "riprel" if form == "P" else "sib"
        body = (f".microfused_load\n    {load} (ufp1, ufp2), seg, {address}, disp\n"
                f"    {op} xmml, xmmh, xmml, xmmh, ufp1, ufp2, {sizes}, ext={ext}")
    return f"def macroop {name} {{\n    {body}\n}};"


microcode = re.sub(r"def macroop (\w+) \{(.*?)\};", _full_width,
                   microcode, flags=re.S)


def _multiply_dword(match):
    name = match.group(1)
    if name.split("_")[0] != "PMULLD":
        return match.group(0)
    form = name.split("_")[-1]
    body, low, high = "", "xmmlm", "xmmhm"
    if form in ("M", "P"):
        load = "ldfpxmmrip" if form == "P" else "ldfpxmm"
        address = "riprel" if form == "P" else "sib"
        body = f".microfused_load\n    {load} (ufp1, ufp2), seg, {address}, disp\n    "
        low, high = "ufp1", "ufp2"
    body += (f"mmulld xmml, xmml, {low}, size=4, ext=Signed\n"
             f"    mmulld xmmh, xmmh, {high}, size=4, ext=Signed")
    return f"def macroop {name} {{\n    {body}\n}};"


microcode = re.sub(r"def macroop (\w+) \{(.*?)\};", _multiply_dword,
                   microcode, flags=re.S)


def _full_shift(match):
    name = match.group(1)
    parts = name.split("_")
    family, form = parts[0], parts[-1]
    if family not in {"PSLLW", "PSLLD", "PSLLQ", "PSRLW", "PSRLD", "PSRLQ",
                      "PSRAW", "PSRAD"}:
        return match.group(0)
    size = {"W": 2, "D": 4, "Q": 8}[family[-1]]
    op = "mxmm" + {"PSLL": "sll", "PSRL": "srl", "PSRA": "sra"}[family[:-1]]
    body = ""
    if form == "I":
        op += "i"
        count = "imm"
    elif form == "XMM":
        body = "mxmmshiftcount ufp1, xmmlm, size=8\n    "
        count = "ufp1"
    else:
        load = "ldfpxmmrip" if form == "P" else "ldfpxmm"
        address = "riprel" if form == "P" else "sib"
        body = f".microfused_load\n    {load} (ufp1, ufp2), seg, {address}, disp\n    "
        count = "ufp1"
    body += f"{op} xmml, xmmh, xmml, xmmh, {count}, size={size}, ext=0"
    return f"def macroop {name} {{\n    {body}\n}};"


microcode = re.sub(r"def macroop (\w+) \{(.*?)\};", _full_shift,
                   microcode, flags=re.S)


def _full_unpack(match):
    name = match.group(1)
    family, form = name.split("_")[0], name.split("_")[-1]
    if not family.startswith("PUNPCK"):
        return match.group(0)
    suffix = family[7:]
    sizes = {"BW": 1, "WD": 2, "DQ": 4, "QDQ": 8}
    if suffix not in sizes:
        return match.group(0)
    high = int(family[6] == "H")
    body = ""
    source = "xmmlm, xmmhm"
    if form in ("M", "P"):
        load = "ldfpxmmrip" if form == "P" else "ldfpxmm"
        address = "riprel" if form == "P" else "sib"
        body = f".microfused_load\n    {load} (ufp1, ufp2), seg, {address}, disp\n    "
        source = "ufp1, ufp2"
    body += f"mxmmunpack xmml, xmmh, xmml, xmmh, {source}, size={sizes[suffix]}, ext={high}"
    return f"def macroop {name} {{\n    {body}\n}};"


microcode = re.sub(r"def macroop (\w+) \{(.*?)\};", _full_unpack,
                   microcode, flags=re.S)


def _pack_mask_shuffle(match):
    name = match.group(1)
    parts = name.split("_")
    family, form = parts[0], parts[2] if len(parts) > 2 else ""
    if family in {"PMOVMSKB", "MOVMSKPS", "MOVMSKPD"}:
        size = {"PMOVMSKB": 1, "MOVMSKPS": 4, "MOVMSKPD": 8}[family]
        body = f"mxmmsign reg, xmmlm, xmmhm, size={size}"
    elif family in {"PACKSSDW", "PACKSSWB", "PACKUSDW", "PACKUSWB"}:
        size = 4 if family.endswith("DW") else 2
        signed = "Signed" if family.startswith("PACKSS") else 0
        body, source = "", "xmmlm, xmmhm"
        if form in ("M", "P"):
            load = "ldfpxmmrip" if form == "P" else "ldfpxmm"
            address = "riprel" if form == "P" else "sib"
            body = f".microfused_load\n    {load} (ufp1, ufp2), seg, {address}, disp\n    "
            source = "ufp1, ufp2"
        body += (f"mxmmpack xmml, xmmh, xmml, xmmh, {source}, "
                 f"srcSize={size}, destSize={size // 2}, ext={signed}")
    elif family in {"PSHUFLW", "PSHUFHW"}:
        body, source = "", "xmmlm, xmmhm"
        if form in ("M", "P"):
            load = "ldfpxmmrip" if form == "P" else "ldfpxmm"
            address = "riprel" if form == "P" else "sib"
            body = f"{load} (ufp1, ufp2), seg, {address}, disp\n    "
            source = "ufp1, ufp2"
        destination = "xmml, xmmh"
        if family == "PSHUFHW":
            destination = "xmmh, xmml"
            source = ", ".join(reversed(source.split(", ")))
        body += f'mxmmwordshuffle {destination}, {source}, size=2, ext=imm'
    else:
        return match.group(0)
    return f"def macroop {name} {{\n    {body}\n}};"


microcode = re.sub(r"def macroop (\w+) \{(.*?)\};", _pack_mask_shuffle,
                   microcode, flags=re.S)


# Legacy 128-bit operations with one explicit ModRM source. Memory sources
# use LSQ loads, and the scalar estimate reads exactly four bytes.
for name, size, immediate in (
    ("PCMPEQQ", 8, False), ("PTEST", 8, False), ("MPSADBW", 1, True),
    ("DPPS", 4, True), ("DPPD", 8, True), ("ROUNDPS", 4, True),
    ("ROUNDPD", 8, True), ("MOVSLDUP", 4, False), ("MOVSHDUP", 4, False),
    ("RSQRTPS", 4, False), ("RSQRTSS", 4, False),
):
    for form in ("XMM", "M", "P"):
        lo, hi = "xmmlm", "xmmhm"
        body = []
        if form != "XMM":
            lo, hi = "ufp1", "ufp2"
            address = "riprel" if form == "P" else "sib"
            if name == "RSQRTSS":
                if form == "P":
                    body.append("rdip t7")
                body.append(f"ldfp {lo}, seg, {address}, disp, dataSize=4")
            else:
                load = "ldfpxmmalignedrip" if form == "P" else "ldfpxmmaligned"
                body.append(f"{load} ({lo}, {hi}), seg, {address}, disp")
        pair = f"xmml, xmmh, {lo}, {hi}"
        if name == "PTEST":
            body.append(f"mptest {pair}, size=8")
        elif name == "PCMPEQQ":
            body.append(f"mxmmcmpi2r xmml, xmmh, {pair}, size=8, ext=0")
        elif name in ("DPPS", "DPPD", "MPSADBW"):
            op = "mpsadbytes" if name == "MPSADBW" else "mdotproduct"
            body.append(f'{op} xmml, xmmh, {pair}, size={size}, ext="IMMEDIATE & 0xff"')
        elif name in ("ROUNDPD", "ROUNDPS"):
            body.append(f'mroundpacked {pair}, size={size}, ext="IMMEDIATE & 0xf"')
        elif name in ("MOVSLDUP", "MOVSHDUP"):
            pick = int(name == "MOVSHDUP")
            body.extend((f"mdupdword xmml, {lo}, size=4, ext={pick}",
                         f"mdupdword xmmh, {hi}, size=4, ext={pick}"))
        elif name == "RSQRTSS":
            body.append(f"mrsqrtlow xmml, {lo}, size=4")
        else:
            body.extend((f"mrsqrtpair xmml, {lo}, size=4",
                         f"mrsqrtpair xmmh, {hi}, size=4"))
        suffix = "_I" if immediate else ""
        microcode += (f"def macroop {name}_XMM_{form}{suffix} {{\n    " +
                      "\n    ".join(body) + "\n};\n")
