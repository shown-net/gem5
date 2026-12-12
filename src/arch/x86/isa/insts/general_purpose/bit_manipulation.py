# SPDX-License-Identifier: BSD-3-Clause
"""Scalar BMI operations with ordered XED register operands."""

microcode = """
def macroop ANDN_R_R {
    .adjust_env bmiOsz
    andnvalue reg, operand1, regm
};
def macroop ANDN_R_M {
    .adjust_env bmiOsz
    ld t1, seg, sib, disp
    andnvalue reg, operand1, t1
};
def macroop ANDN_R_P {
    .adjust_env bmiOsz
    rdip t7
    ld t1, seg, riprel, disp
    andnvalue reg, operand1, t1
};

def macroop BEXTR_R_R {
    .adjust_env bmiOsz
    bextrshift t2, regm, operand2
    bextrmask reg, t2, operand2
};
def macroop BEXTR_R_M {
    .adjust_env bmiOsz
    ld t1, seg, sib, disp
    bextrshift t2, t1, operand2
    bextrmask reg, t2, operand2
};
def macroop BEXTR_R_P {
    .adjust_env bmiOsz
    ldrip t1, seg, riprel, disp
    bextrshift t2, t1, operand2
    bextrmask reg, t2, operand2
};

def macroop TZCNT_R_R {
    tzcntvalue reg, regm
};
def macroop TZCNT_R_M {
    ld t1, seg, sib, disp
    tzcntvalue reg, t1
};
def macroop TZCNT_R_P {
    ldrip t1, seg, riprel, disp
    tzcntvalue reg, t1
};
"""

for name in ("MULX", "MULX_D", "BZHI", "PDEP", "PEXT", "RORX", "SARX",
             "SHLX", "SHRX"):
    for form in ("R", "M", "P"):
        source = "regm" if form == "R" else "t1"
        body = [".adjust_env bmiOsz"]
        if name in ("MULX", "MULX_D") and form != "R":
            body += [".delivery_group 0, 2", ".allocation_group 0, 2"]
        if form == "M":
            body.append("ld t1, seg, sib, disp")
        elif form == "P":
            body.append("ldrip t1, seg, riprel, disp")
        if name == "MULX_D":
            # The two 32-bit halves use independent post-product services.
            # Preserve both inputs until the multiply and keep the high
            # architectural write last for aliased destinations.
            body += [f"mulxproduct t2, rdx, {source}",
                     "mulxlow operand1, t2", "mulxhigh reg"]
        elif name == "MULX":
            # If the destinations alias, the architecturally last (high)
            # write wins. Both inputs are captured before the first write.
            body += [f"mulxproduct operand1, rdx, {source}", "mulxhigh reg"]
        elif name in ("PDEP", "PEXT"):
            body.append(f"{name.lower()}value reg, operand1, {source}")
        elif name == "RORX":
            body.append(f'rorxvaluei reg, {source}, "IMMEDIATE & 0xff"')
        else:
            body.append(f"{name.lower()}value reg, {source}, operand2")
        suffix = "_I" if name == "RORX" else ""
        microcode += (f"def macroop {name}_R_{form}{suffix} {{\n    "
                      + "\n    ".join(body) + "\n};\n")

for name, operation in (("BLSI", "blsivalue"), ("BLSMSK", "blsmskvalue"),
                        ("BLSR", "blsrvalue")):
    microcode += f"""
def macroop {name}_R {{
    .adjust_env bmiOsz
    {operation} operand0, reg
}};
def macroop {name}_M {{
    .adjust_env bmiOsz
    ld t1, seg, sib, disp
    {operation} operand0, t1
}};
def macroop {name}_P {{
    .adjust_env bmiOsz
    rdip t7
    ld t1, seg, riprel, disp
    {operation} operand0, t1
}};
"""
