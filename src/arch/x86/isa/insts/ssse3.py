# SPDX-License-Identifier: BSD-3-Clause

_binary = {
    "PHADDW": ("horizontal", 2, 0),
    "PHADDD": ("horizontal", 4, 0),
    "PHADDSW": ("horizontal", 2, 2),
    "PHSUBW": ("horizontal", 2, 1),
    "PHSUBD": ("horizontal", 4, 1),
    "PHSUBSW": ("horizontal", 2, 3),
    "PMADDUBSW": ("pmaddubsw", 1, 0),
    "PMULHRSW": ("pmulhrsw", 2, 0),
    "PSIGNB": ("psign", 1, 0),
    "PSIGNW": ("psign", 2, 0),
    "PSIGND": ("psign", 4, 0),
    "PALIGNR": ("palignr", 8, '"IMMEDIATE & 0xff"'),
}

_mmx = {
    "PSHUFB": ("pshufb", 1, 0),
    "PABSB": ("pabs", 1, 0),
    "PABSW": ("pabs", 2, 0),
    "PABSD": ("pabs", 4, 0),
}


def macroops(xmm):
    register = "XMM" if xmm else "MMX"
    families = _binary if xmm else {**_binary, **_mmx}
    parts = []
    for name, (op, size, ext) in families.items():
        imm = "_I" if name == "PALIGNR" else ""
        for form in (register, "M", "P"):
            body = []
            if xmm:
                source = "xmmlm, xmmhm"
                if form != register:
                    load = "ldfpxmmalignedrip" if form == "P" else "ldfpxmmaligned"
                    address = "riprel" if form == "P" else "sib"
                    body.append(f"{load} (ufp1, ufp2), seg, {address}, disp")
                    source = "ufp1, ufp2"
                if name == "PHADDW":
                    body += [
                        f"phaddeven ufp3, ufp4, xmml, xmmh, {source}, size=2",
                        f"phaddodd ufp5, ufp6, xmml, xmmh, {source}, size=2",
                        "phaddsum xmml, xmmh, ufp3, ufp4, ufp5, ufp6, size=2",
                    ]
                else:
                    body.append(
                        f"mxmm{op} xmml, xmmh, xmml, xmmh, {source}, "
                        f"size={size}, ext={ext}"
                    )
            else:
                source = "mmxm"
                if form != register:
                    address = "riprel" if form == "P" else "sib"
                    if form == "P":
                        body.append("rdip t7")
                    body.append(f"ldfp ufp1, seg, {address}, disp, dataSize=8")
                    source = "ufp1"
                if name == "PHADDW":
                    body += [
                        f"mmphaddeven ufp3, mmx, {source}, size=2",
                        f"mmphaddodd ufp4, mmx, {source}, size=2",
                        "mmphaddsum mmx, ufp3, ufp4, size=2",
                    ]
                elif op == "pabs":
                    body.append(f"pabs mmx, {source}, size={size}")
                else:
                    body.append(f"m{op} mmx, mmx, {source}, size={size}, ext={ext}")
                if name != "PHADDW":
                    body.append("mmxenter size=2")
            parts.append(
                f"def macroop {name}_{register}_{form}{imm} {{\n    "
                + "\n    ".join(body)
                + "\n};\n"
            )
    return "\n".join(parts)
