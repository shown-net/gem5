# SPDX-License-Identifier: BSD-3-Clause
"""Compile x86 constructors and SPR actions from the same XED form index.

The ISA parser imports emit() to instantiate the functional microcode.
Executing this module joins declarations to the linked kit's operand records.
Only the generated action catalog is needed by the board at run time.
"""

import sys
from pathlib import Path
from typing import NamedTuple


constructors = {}
contracts = {}
fused_vector_loads = set()
Reg, Mem, Imm, One, XMM, MMX, Offset = range(7)
WRITE = dict(memory_store_address="store_address", memory_store_data="store_data")
RMW = dict(memory_read="load", **WRITE)
UNSPLIT = dict(memory_read="load", memory_store="store_address")


def family(kind, classes, template=None, operands=""):
    for key in classes.split():
        if key in constructors:
            raise ValueError(f"duplicate constructor for {key}")
        args = tuple(operands.replace(",", " ").split())
        constructors[key] = (kind, template or key, args)


def actions(classes, *signatures, when=None, fuse_vector_load=False, **resources):
    for key in classes.split():
        if fuse_vector_load:
            if (XMM, Mem) not in signatures:
                raise ValueError(f"{key} has no vector memory source")
            fused_vector_loads.add(key)
        for signature in signatures:
            roles = resources.copy()
            if Mem in signature[1:]:
                roles["memory_read"] = "load"
            contracts.setdefault((key, signature), []).append((when, roles))


family("Direct",
       "CLAC CLC CLD CMC EMMS FABS FCHS FCOS FLD1 FLDL2E FLDL2T FLDLG2 "
       "FLDLN2 FLDPI FLDZ FPREM FPREM1 FPTAN FSIN FSINCOS FYL2X LAHF LEAVE "
       "LFENCE MFENCE PAUSE RDPMC RDTSC RDTSCP SAHF SFENCE STAC STC STD XLAT")
family("Direct", "CVTSD2SI CVTSS2SI CVTTSS2SI", operands="Gpr0d, XmmMem1")
family("Direct", "CVTTSD2SI", operands="Gpr0dp, XmmMem1")
family("Direct", "EXTRACTPS PEXTRD", operands="GprMem0d, Xmm1, Immediate")
family("Direct", "PEXTRQ", operands="GprMem0q, Xmm1, Immediate")
family("Direct", "ENTER", operands="Immediate, Immediate")
family("Direct", "FLDENV FNSTENV", operands="Memory")
family("Direct", "LDMXCSR STMXCSR", operands="Memoryd")
family("Direct", "CMPXCHG8B", operands="Memorydp")
family("Direct", "MOVNTQ", operands="Memoryq, Mmx1")
family("Direct", "MOVNTDQ MOVNTPD MOVNTPS", operands="Memoryq, Xmm1")
family("Direct", "MASKMOVQ", operands="Mmx0, Mmx1")
family("Direct", "PFMUL PFSUB PFSUBR PMULHRW", operands="Mmx0, MmxMem1")
family("Direct", "MOVDQ2Q", operands="Mmx0, Xmm1")
family("Direct",
       "CVTPD2PI CVTPS2PI CVTTPD2PI CVTTPS2PI", operands="Mmx0, XmmMem1")
family("Direct", "PINSRD", operands="Xmm0, GprMem1d, Immediate")
family("Direct", "CVTSI2SD CVTSI2SS", operands="Xmm0, GprMem1dp")
family("Direct", "PINSRQ", operands="Xmm0, GprMem1q, Immediate")
family("Direct", "MOVNTDQA", operands="Xmm0, Memory")
family("Direct", "LDDQU", operands="Xmm0, Memoryq")
family("Direct", "MOVQ2DQ", operands="Xmm0, Mmx1")
family("Direct", "CVTPI2PD CVTPI2PS", operands="Xmm0, MmxMem1")
family("Direct", "MASKMOVDQU MOVHLPS MOVLHPS", operands="Xmm0, Xmm1")
family("Direct",
       "MOVSHDUP MOVSLDUP PCMPEQQ PTEST RSQRTPS RSQRTSS", operands="Xmm0, XmmMem1")
family("Direct",
       "DPPD DPPS MPSADBW ROUNDPD ROUNDPS", operands="Xmm0, XmmMem1, Immediate")
family("Direct", "CDQE", operands="rAv")
family("Direct", "CQO", operands="rAv,rDv")
family("Direct", "CBW CWDE", template="CDQE", operands="rAv")
family("Direct", "CMPXCHG16B", template="CMPXCHG8B", operands="Memorydp")
family("Direct",
       "CMPXCHG16B_LOCK CMPXCHG8B_LOCK", template="CMPXCHG8B_LOCKED", operands="Memorydp")
family("Direct", "CDQ CWD", template="CQO", operands="rAv,rDv")
family("Direct",
       "CLDEMOTE ENDBR32 ENDBR64 PREFETCHIT0 PREFETCHIT1 PREFETCHRST2", template="HINT_NOP")
family("Direct",
       "PCMPESTRI64", template="PCMPESTRI", operands="Xmm0, XmmMem1, Immediate")
family("Direct",
       "PCMPESTRM64", template="PCMPESTRM", operands="Xmm0, XmmMem1, Immediate")
family("Direct",
       "PCMPISTRI64", template="PCMPISTRI", operands="Xmm0, XmmMem1, Immediate")
family("Bswap", "BSWAP")
family("Control",
       "CALL_NEAR JB JBE JL JLE JMP JNB JNBE JNL JNLE JNO JNP JNS JNZ JO "
       "JP JRCXZ JS JZ LOOP LOOPE LOOPNE")
family("Control", "JCXZ JECXZ", template="JRCXZ")
family("DoubleShift", "SHLD SHRD")
family("Direct", "CLFLUSH CLFLUSHOPT CLWB", operands="Memoryb")
family("Direct", "PREFETCHW PREFETCH_EXCLUSIVE", template="PREFETCH", operands="Memoryb")
family("Direct", "PREFETCHNTA PREFETCHT0 PREFETCHT1 PREFETCHT2",
       template="PREFETCH_T0", operands="Memoryb")
family("Return", "RET_NEAR")
family("Shift", "RCL RCR ROL ROR SAR SHR")
family("Shift", "SHL", template="SAL")
family("VectorBinary",
       "ADDPD ADDPS ADDSD ADDSS ADDSUBPD ADDSUBPS AESDEC AESDECLAST AESENC "
       "AESENCLAST AESIMC ANDNPD ANDNPS ANDPD ANDPS BLENDVPD BLENDVPS "
       "COMISD COMISS CVTDQ2PD CVTDQ2PS CVTPD2DQ CVTPD2PS CVTPS2DQ "
       "CVTPS2PD CVTSD2SS CVTSS2SD CVTTPD2DQ CVTTPS2DQ DIVPD DIVPS DIVSD "
       "DIVSS GF2P8MULB HADDPD HADDPS HSUBPD HSUBPS MAXPD MAXPS MAXSD "
       "MAXSS MINPD MINPS MINSD MINSS MOVAPD MOVAPS MOVDDUP MOVDQA MOVDQU "
       "MOVUPD MOVUPS MULPD MULPS MULSD MULSS ORPD ORPS PABSB PABSD PABSW "
       "PACKSSDW PACKSSWB PACKUSDW PACKUSWB PADDB PADDD PADDQ PADDSB "
       "PADDSW PADDUSB PADDUSW PADDW PAND PANDN PAVGB PAVGW PBLENDVB "
       "PCMPEQB PCMPEQD PCMPEQW PCMPGTB PCMPGTD PCMPGTQ PCMPGTW PHADDD "
       "PHADDSW PHADDW PHMINPOSUW PHSUBD PHSUBSW PHSUBW PMADDUBSW PMADDWD "
       "PMAXSB PMAXSD PMAXSW PMAXUB PMAXUD PMAXUW PMINSB PMINSD PMINSW "
       "PMINUB PMINUD PMINUW PMOVSXBD PMOVSXBQ PMOVSXBW PMOVSXDQ PMOVSXWD "
       "PMOVSXWQ PMOVZXBD PMOVZXBQ PMOVZXBW PMOVZXDQ PMOVZXWD PMOVZXWQ "
       "PMULDQ PMULHRSW PMULHUW PMULHW PMULLD PMULLW PMULUDQ POR PSADBW "
       "PSHUFB PSIGNB PSIGND PSIGNW PSUBB PSUBD PSUBQ PSUBSB PSUBSW "
       "PSUBUSB PSUBUSW PSUBW PUNPCKHBW PUNPCKHDQ PUNPCKHQDQ PUNPCKHWD "
       "PUNPCKLBW PUNPCKLDQ PUNPCKLQDQ PUNPCKLWD PXOR RCPPS RCPSS SHA1MSG1 "
       "SHA1MSG2 SHA1NEXTE SHA256MSG1 SHA256MSG2 SHA256RNDS2 SQRTPD SQRTPS "
       "SQRTSD SQRTSS SUBPD SUBPS SUBSD SUBSS UCOMISD UCOMISS UNPCKHPD "
       "UNPCKHPS UNPCKLPD UNPCKLPS XORPD XORPS")
family("VectorImmediate",
       "AESKEYGENASSIST BLENDPD BLENDPS CMPPD CMPPS CMPSS GF2P8AFFINEINVQB "
       "GF2P8AFFINEQB PALIGNR PBLENDW PCLMULQDQ PCMPESTRI PCMPESTRM "
       "PCMPISTRI PCMPISTRM PSHUFD PSHUFHW PSHUFLW PSHUFW SHA1RNDS4 SHUFPD "
       "SHUFPS")
family("VectorImmediate", "CMPSD_XMM", template="CMPSD")
family("VectorShift",
       "PSLLD PSLLDQ PSLLQ PSLLW PSRAD PSRAW PSRLD PSRLDQ PSRLQ PSRLW")
family("VectorToGpr", "MOVMSKPD MOVMSKPS PMOVMSKB")
family("X87", "FADD FADDP FDIV FDIVP FMUL FMULP FSUB FSUBP FSUBRP")
family("X87Transfer", "FCOMI FILD FISTP FLD FST FSTP FUCOMI FUCOMIP")


# Choose among functional templates at build time. These predicates see
# ordered XED operands, including implicit accumulators, without parsing a
# textual iform. Mode checks and exceptional dispatch stay in decoder/*.isa.
family("Direct", "BEXTR BZHI SARX SHLX SHRX", operands="Gpr0dp, GprMem1dp")
family("Direct", "PDEP PEXT", operands="Gpr0dp, GprMem2dp")
family("Direct", "RORX", operands="Gpr0dp, GprMem1dp, Immediate")
family("Direct", "SETB SETBE SETL SETLE SETNB SETNBE SETNL SETNLE "
       "SETNO SETNP SETNS SETNZ SETO SETP SETS SETZ", operands="GprMem0b")

variants = {}


def variant(classes, predicate, operands, template=None, kind="Direct"):
    for key in classes.split():
        if key in constructors:
            raise ValueError(f"{key} already has an unconditional constructor")
        choices = variants.setdefault(key, [])
        symbol = f"{key}_{len(choices)}"
        choices.append((predicate, symbol))
        constructors[symbol] = (kind, template or key, tuple(operands.split()))


def scalar_signature(operands):
    # A memory operand paired with the implicit accumulator is moffs.
    # Immediate AL/AX/EAX/RAX operations still use an ordinary GPR.
    absolute = any(op.implicit and op.kind == Reg for op in operands)
    return tuple(Offset if absolute and op.kind == Mem else op.kind
                 for op in operands)


def scalar(classes, *signatures):
    """Bind the functional operands once, leaving only width and RIP dynamic."""
    for key in classes.split():
        template = key.replace("_LOCK", "_LOCKED")
        for signature in signatures:
            operands = " ".join(
                f"Gpr{i}" if kind == Reg else
                {Mem: "Memory", Imm: "Immediate", Offset: "Offset"}[kind]
                for i, kind in enumerate(signature))
            variant(key, lambda op, sig=signature: scalar_signature(op) == sig,
                    operands, template, kind="Scalar")


alu = "ADC ADD AND OR SBB SUB XOR"
scalar(alu + " CMP", (Reg, Reg), (Reg, Mem), (Mem, Reg), (Reg, Imm), (Mem, Imm))
scalar(" ".join(key + "_LOCK" for key in alu.split()), (Mem, Reg), (Mem, Imm))
scalar("ADCX ADOX BSF BSR CMOVB CMOVBE CMOVL CMOVLE CMOVNB CMOVNBE CMOVNL "
       "CMOVNLE CMOVNO CMOVNP CMOVNS CMOVNZ CMOVO CMOVP CMOVS CMOVZ "
       "LZCNT MOVSXD POPCNT TZCNT", (Reg, Reg), (Reg, Mem))
scalar("LEA", (Reg, Mem))
scalar("MOV", (Reg, Reg), (Reg, Mem), (Mem, Reg), (Reg, Imm), (Mem, Imm),
       (Reg, Offset), (Offset, Reg))
scalar("MOVBE", (Reg, Mem), (Mem, Reg))
scalar("MOVNTI", (Mem, Reg))
scalar("TEST", (Reg, Reg), (Mem, Reg), (Reg, Imm), (Mem, Imm))
scalar("DEC FNSTSW INC LMSW NEG NOT SMSW", (Reg,), (Mem,))
scalar("FLDCW FNSTCW DEC_LOCK INC_LOCK NEG_LOCK NOT_LOCK", (Mem,))


for key in ("BT", "BTC", "BTR", "BTS"):
    variant(key, lambda op: op[1].kind == Reg, "GprMem0v Gpr1v")
    variant(key, lambda op: op[1].kind == Imm, "GprMem0v Immediate")
    if key != "BT":
        variant(key + "_LOCK", lambda op: op[1].kind == Reg,
                "Memoryv Gpr1v", key + "_LOCKED")
        variant(key + "_LOCK", lambda op: op[1].kind == Imm,
                "Memoryv Immediate", key + "_LOCKED")

for key in ("MUL", "IMUL", "DIV", "IDIV"):
    variant(key, lambda op: len(op) == 1 and op[0].width == "B",
            "GprMem0w" if key == "DIV" else "GprMem0b", key + "_B")
    variant(key, lambda op: len(op) == 1 and op[0].width == "V", "GprMem0v")
variant("IMUL", lambda op: len(op) == 2, "Gpr0v GprMem1v")
variant("IMUL", lambda op: len(op) == 3, "Gpr0v GprMem1v Immediate")
variant("MULX", lambda op: op[0].width == "D", "Gpr0dp GprMem2dp", "MULX_D")
variant("MULX", lambda op: op[0].width == "Q", "Gpr0dp GprMem2dp")

for key in ("MOVSX", "MOVZX"):
    variant(key, lambda op: op[1].width == "B", "Gpr0v GprMem1v", key + "_B")
    variant(key, lambda op: op[1].width == "W", "Gpr0v GprMem1v", key + "_W")
for key in ("CMPXCHG", "XADD"):
    variant(key, lambda op: op[0].width == "B", "GprMem0b Gpr1b")
    variant(key, lambda op: op[0].width == "V", "GprMem0v Gpr1v")
    variant(key + "_LOCK", lambda op: op[0].width == "B",
            "Memoryb Gpr1b", key + "_LOCKED")
    variant(key + "_LOCK", lambda op: op[0].width == "V",
            "Memoryv Gpr1v", key + "_LOCKED")
variant("XCHG", lambda op: op[1].implicit, "Gpr0v rAv")
variant("XCHG", lambda op: op[0].kind == Reg and op[0].width == "B",
        "GprMem0b Gpr1b")
variant("XCHG", lambda op: op[0].kind == Reg and op[0].width == "V"
        and not op[1].implicit, "GprMem0v Gpr1v")
variant("XCHG", lambda op: op[0].kind == Mem and op[0].width == "B",
        "Memoryb Gpr1b", "XCHG_LOCKED")
variant("XCHG", lambda op: op[0].kind == Mem and op[0].width == "V",
        "Memoryv Gpr1v", "XCHG_LOCKED")

variant("CRC32", lambda op: op[1].width == "B", "Gpr0v GprMem1v", "CRC32_B")
variant("CRC32", lambda op: op[1].width == "V", "Gpr0v GprMem1v")
for key in ("MOVHPD", "MOVHPS", "MOVLPD", "MOVLPS"):
    variant(key, lambda op: op[0].kind == Mem, "Memoryq Xmm1")
    variant(key, lambda op: op[1].kind == Mem, "Xmm0 Memoryq")
for key in ("INSERTPS", "ROUNDSD", "ROUNDSS"):
    variant(key, lambda op: op[1].kind == Mem,
            "Xmm0 Memoryq Immediate" if key == "ROUNDSD" else "Xmm0 Memoryd Immediate")
    variant(key, lambda op: op[1].kind == XMM, "Xmm0 XmmMem1 Immediate")
variant("PEXTRB", lambda op: op[0].kind == Mem, "Memoryb Xmm1 Immediate")
variant("PEXTRB", lambda op: op[0].kind == Reg, "Gpr0d Xmm1 Immediate")
variant("PEXTRW", lambda op: op[1].kind == XMM, "Gpr0d Xmm1 Immediate")
variant("PEXTRW", lambda op: op[1].kind == MMX, "Gpr0d Mmx1 Immediate")
variant("PEXTRW_SSE4", lambda op: op[0].kind == Reg, "Gpr0d Xmm1 Immediate", "PEXTRW")
variant("PEXTRW_SSE4", lambda op: op[0].kind == Mem, "Memoryw Xmm1 Immediate", "PEXTRW")
variant("PINSRB", lambda op: op[1].kind == Reg, "Xmm0 Gpr1q Immediate")
variant("PINSRB", lambda op: op[1].kind == Mem, "Xmm0 Memoryb Immediate")
variant("PINSRW", lambda op: op[0].kind == XMM, "Xmm0 GprMem1w Immediate")
variant("PINSRW", lambda op: op[0].kind == MMX, "Mmx0 GprMem1w Immediate")
variant("MOVD", lambda op: op[0].kind == MMX, "Mmx0 GprMem1dp")
variant("MOVD", lambda op: op[1].kind == MMX, "GprMem0dp Mmx1")
variant("MOVD", lambda op: op[0].kind == XMM, "Xmm0 GprMem1dp")
variant("MOVD", lambda op: op[1].kind == XMM, "GprMem0dp Xmm1")

# Memory sources add the native load action automatically.
actions('ADC', (Mem, Imm), adc_data_immediate='alu', adc_flags_immediate='alu',
        memory_store='store_address', **RMW)
actions('ADC', (Reg, Imm), integer_adc_immediate='alu')
actions('ADC', (Mem, Reg), adc_data='alu', adc_flags='alu',
        carry_input='alu', **RMW)
actions('ADC', (Reg, Mem), (Reg, Reg), integer_adc='alu')
actions('ADCX', (Reg, Mem), (Reg, Reg), add_carry='alu')
actions('ADD', (Mem, Imm), integer_add_immediate='alu', **RMW)
actions('ADD', (Reg, Imm), integer_add_immediate='alu')
actions('ADD', (Mem, Reg), integer_add='alu', **RMW)
actions('ADD', (Reg, Mem), (Reg, Reg), integer_add='alu')
actions('ADDPD ADDPS', (XMM, Mem), (XMM, XMM),
        mxmmaddf='fp_pipeline', fuse_vector_load=True)
actions('HADDPD HADDPS', (XMM, Mem), (XMM, XMM),
        mxmmaddf='fp_pipeline')
actions('ADDSD ADDSS', (XMM, Mem), (XMM, XMM), mxmmadds='fp_pipeline', fuse_vector_load=True)
actions('ADDSUBPD ADDSUBPS', (XMM, Mem), (XMM, XMM),
        mxmmaddsubf='fp_pipeline', fuse_vector_load=True)
actions('ADD_LOCK', (Mem, Imm), integer_add='alu',
        integer_add_immediate='alu', **UNSPLIT)
actions('ADD_LOCK', (Mem, Reg), integer_add='alu', **UNSPLIT)
actions('ADOX', (Reg, Mem), (Reg, Reg), add_overflow='alu')
actions('AESDEC', (XMM, Mem), (XMM, XMM), aesdec='vector')
actions('AESDECLAST', (XMM, Mem), (XMM, XMM), aesdeclast='vector')
actions('AESENC', (XMM, Mem), (XMM, XMM), aesenc='vector')
actions('AESENCLAST', (XMM, Mem), (XMM, XMM), aesenclast='vector')
actions('AND', (Mem, Imm), integer_and='alu',
        integer_and_immediate='alu', **UNSPLIT)
actions('AND', (Reg, Imm), integer_and_immediate='alu')
actions('AND', (Mem, Reg), integer_and='alu', **RMW)
actions('AND', (Reg, Mem), (Reg, Reg), integer_and='alu')
actions('ANDN', (Reg, Reg, Mem), (Reg, Reg, Reg), andnvalue='alu')
actions('ANDNPD ANDNPS', (XMM, Mem), (XMM, XMM), packed_andnot='vector', fuse_vector_load=True)
actions('ANDPD ANDPS', (XMM, Mem), (XMM, XMM), packed_and='vector', fuse_vector_load=True)
actions('BEXTR', (Reg, Mem, Reg), (Reg, Reg, Reg), bextrmask='alu',
        bextrshift='alu')
actions('BLSI', (Reg, Mem), (Reg, Reg), blsivalue='alu')
actions('BLSMSK', (Reg, Mem), (Reg, Reg), blsmskvalue='alu')
actions('BLSR', (Reg, Mem), (Reg, Reg), blsrvalue='alu')
actions('BSF', (Reg, Mem), (Reg, Reg), bsfvalue='alu')
actions('BSR', (Reg, Mem), (Reg, Reg), bsrvalue='alu')
actions('BT', (Mem, Imm), btvaluei='alu', memory_read='load')
actions('BT', (Reg, Imm), btvaluei='alu')
actions('BT', (Reg, Reg), btvalue='alu')
actions('BTC', (Mem, Imm), btcvaluei='alu', **UNSPLIT)
actions('BTC', (Reg, Imm), btcvaluei='alu')
actions('BTC', (Reg, Reg), btcvalue='alu')
actions('BTR', (Mem, Imm), btrvaluei='alu', **UNSPLIT)
actions('BTR', (Reg, Imm), btrvaluei='alu')
actions('BTR', (Reg, Reg), btrvalue='alu')
actions('BTS', (Mem, Imm), btsvaluei='alu', **UNSPLIT)
actions('BTS', (Reg, Imm), btsvaluei='alu')
actions('BTS', (Reg, Reg), btsvalue='alu')
actions('BZHI', (Reg, Mem, Reg), (Reg, Reg, Reg), bzhivalue='alu')
actions('CMOVB', (Reg, Mem), (Reg, Reg), cmovbvalue='alu')
actions('CMOVBE', (Reg, Mem), (Reg, Reg), cmovcondition='alu',
        conditionbe='alu')
actions('CMOVL', (Reg, Mem), (Reg, Reg), cmovlvalue='alu')
actions('CMOVLE', (Reg, Mem), (Reg, Reg), cmovlevalue='alu')
actions('CMOVNB', (Reg, Mem), (Reg, Reg), cmovnbvalue='alu')
actions('CMOVNBE', (Reg, Mem), (Reg, Reg), cmovcondition='alu',
        conditionnbe='alu')
actions('CMOVNL', (Reg, Mem), (Reg, Reg), cmovnlvalue='alu')
actions('CMOVNLE', (Reg, Mem), (Reg, Reg), cmovnlevalue='alu')
actions('CMOVNO', (Reg, Mem), (Reg, Reg), cmovnovalue='alu')
actions('CMOVNP', (Reg, Mem), (Reg, Reg), cmovnpvalue='alu')
actions('CMOVNS', (Reg, Mem), (Reg, Reg), cmovnsvalue='alu')
actions('CMOVNZ', (Reg, Mem), (Reg, Reg), cmovnzvalue='alu')
actions('CMOVO', (Reg, Mem), (Reg, Reg), cmovovalue='alu')
actions('CMOVP', (Reg, Mem), (Reg, Reg), cmovpvalue='alu')
actions('CMOVS', (Reg, Mem), (Reg, Reg), cmovsvalue='alu')
actions('CMOVZ', (Reg, Mem), (Reg, Reg), cmovzvalue='alu')
actions('CMP', (Mem, Imm), compare_flags_immediate='alu', memory_read='load')
actions('CMP', (Reg, Imm), compare_flags_immediate='alu')
actions('CMP', (Mem, Reg), compare_flags='alu', memory_read='load')
actions('CMP', (Reg, Mem), (Reg, Reg), compare_flags='alu')
actions(
        'BLENDPD BLENDPS CMPPD CMPPS DPPD MPSADBW PBLENDW PCMPISTRI '
        'PCMPISTRM PINSRB PINSRD PINSRQ PINSRW ROUNDPD ROUNDPS ROUNDSD '
        'ROUNDSS',
        (XMM, Mem, Imm))
actions('CMPSS', (XMM, Mem, Imm), (XMM, XMM, Imm), mcmpf2r='vector')
actions('CRC32', (Reg, Mem), (Reg, Reg), crc32value='alu')
actions('CVTPI2PS CVTSI2SD', (XMM, Mem), cvti2f='vector')
actions('CVTSI2SS', (XMM, Mem), when=lambda op: op[1].width == "D", cvti2f='vector')
actions('CVTSI2SS', (XMM, Mem), when=lambda op: op[1].width == "Q")
actions('CVTSD2SS', (XMM, Mem), (XMM, XMM), scalar_convert='convert',
        scalar_merge='shuffle')
actions('CVTSS2SD', (XMM, Mem), cvtf2f='vector')
actions('CVTPD2PI CVTTPD2PI', (MMX, Mem), (MMX, XMM), cvtf2i='vector')
actions('CVTPS2PI CVTTPS2PI', (MMX, Mem), cvtf2i='vector')
actions('CVTSD2SI CVTSS2SI CVTTSD2SI CVTTSS2SI', (Reg, Mem), (Reg, XMM),
        cvtf2i='alu', mov2int='alu')
actions('DEC', (Mem,), integer_sub_immediate='alu', **RMW)
actions('DEC', (Reg,), integer_sub_immediate='alu')
actions('DIVPD DIVPS', (XMM, Mem), (XMM, XMM), mxmmdivf='fp_divider', fuse_vector_load=True)
actions('DIVSD DIVSS', (XMM, Mem), (XMM, XMM), mxmmdivs='fp_divider', fuse_vector_load=True)
actions('EXTRACTPS PEXTRB PEXTRD PEXTRQ', (Mem, XMM, Imm),
        memory_store='store_address')
actions('GF2P8AFFINEINVQB', (XMM, Mem, Imm), (XMM, XMM, Imm),
        gf2p8affineinvqb='vector')
actions('GF2P8AFFINEQB', (XMM, Mem, Imm), (XMM, XMM, Imm),
        gf2p8affineqb='vector')
actions('GF2P8MULB', (XMM, Mem), (XMM, XMM), gf2p8mulb='vector')
actions('IMUL', (Reg, Mem), (Reg, Mem, Imm))
actions('INC', (Mem,), integer_add_immediate='alu', **RMW)
actions('INC', (Reg,), integer_add_immediate='alu')
actions('INC_LOCK', (Mem,), integer_add_immediate='alu', **UNSPLIT)
actions('LFENCE', (), fence_enter='alu', lfence='alu')
actions('LZCNT', (Reg, Mem), (Reg, Reg), lzcntvalue='alu')
actions('MAXSD MAXSS', (XMM, Mem), (XMM, XMM), mmaxf='vector')
actions('MINSD MINSS', (XMM, Mem), (XMM, XMM), mminf='vector')
actions('MOV', (Mem, Reg), when=lambda op: not op[1].implicit, **WRITE)
actions('MOV', (Mem, Reg), when=lambda op: op[1].implicit,
        memory_store='store_address')
actions('MOV MOVSXD', (Reg, Mem))
actions('MOV XCHG', (Reg, Reg), mov='alu')
actions('MOVBE', (Reg, Mem), movbevalue='alu')
actions('MOVBE', (Mem, Reg), memory_store='store_address')
actions('MOVD', (XMM, Reg), mxmmfromint='vector')
actions('MOVD', (Reg, XMM), mxmmtoint='vector')
actions('MOVD', (MMX, Reg), mov2fp='vector')
actions('MOVD', (Reg, MMX), mov2int='vector')
actions('MOVD MOVQ', (MMX, Mem), (XMM, Mem))
actions('MOVD MOVQ', (Mem, MMX), (Mem, XMM),
        memory_store='store_address')
actions('MOVHPD MOVHPS', (XMM, Mem), mxmmmergehi='vector', fuse_vector_load=True)
actions(
        'MOVAPD MOVAPS MOVDQA MOVDQU MOVHPD MOVHPS MOVLPD MOVLPS MOVNTDQ '
        'MOVNTPD MOVNTPS MOVSS MOVUPD MOVUPS',
        (Mem, XMM), **WRITE)
actions('MOVLPD MOVLPS', (XMM, Mem), mxmmmergelo='vector', fuse_vector_load=True)
actions('MOVMSKPD MOVMSKPS PMOVMSKB', (Reg, XMM), mxmmsign='vector')
actions('MOVNTQ', (Mem, MMX), **WRITE)
actions('MOVQ', (XMM, XMM), mxmmmovq='vector')
for key, byte, word in (("MOVSX", "sextbyte", "sexti"),
                        ("MOVZX", "zextbyte", "zexti")):
    actions(key, (Reg, Reg), when=lambda op: op[1].width == "B", **{byte: "alu"})
    actions(key, (Reg, Reg), when=lambda op: op[1].width == "W", **{word: "alu"})
    actions(key, (Reg, Mem), when=lambda op: op[0].width == "W", **{word: "alu"})
    actions(key, (Reg, Mem), when=lambda op: op[0].width != "W")

actions(
        'AESIMC BLENDVPD BLENDVPS CVTDQ2PD CVTDQ2PS CVTPD2DQ CVTPD2PS '
        'CVTPI2PD CVTPS2DQ CVTPS2PD CVTTPD2DQ CVTTPS2DQ LDDQU MAXPD MAXPS '
        'MINPD MINPS MOVAPD MOVAPS MOVDQA MOVDQU MOVSHDUP MOVSLDUP MOVSS '
        'MOVUPD MOVUPS PABSB PABSD PABSW PBLENDVB PMOVSXBD PMOVSXBQ '
        'PMOVSXBW PMOVSXDQ PMOVSXWD PMOVSXWQ PMOVZXBD PMOVZXBQ PMOVZXBW '
        'PMOVZXDQ PMOVZXWD PMOVZXWQ PMULDQ PTEST RCPPS RSQRTPS UNPCKHPD '
        'UNPCKHPS UNPCKLPD UNPCKLPS',
        (XMM, Mem))
actions('DIV IDIV IMUL MUL', (Mem,), memory_read='load')
actions('MULPD MULPS', (XMM, Mem), (XMM, XMM), mxmmmulf='fp_pipeline', fuse_vector_load=True)
actions('MULSD MULSS', (XMM, Mem), (XMM, XMM), mxmmmuls='fp_pipeline', fuse_vector_load=True)
for width, service in (("D", "alu"), ("Q", "shuffle")):
    actions("MULX", (Reg, Reg, Mem), (Reg, Reg, Reg),
            when=lambda op, width=width: op[0].width == width,
            product_high=service, unsigned_product="multiply")
actions('NEG', (Mem,), integer_sub='alu', **RMW)
actions('NEG', (Reg,), integer_sub='alu')
actions('NOT', (Mem,), notvalue='alu', **RMW)
actions('NOT', (Reg,), notvalue='alu')
actions('OR', (Mem, Imm), integer_or='alu', integer_or_immediate='alu', **UNSPLIT)
actions('OR', (Reg, Imm), integer_or_immediate='alu')
actions('OR', (Mem, Reg), integer_or='alu', **RMW)
actions('OR', (Reg, Mem), (Reg, Reg), integer_or='alu')
actions('ORPD ORPS', (XMM, Mem), (XMM, XMM), packed_or='vector', fuse_vector_load=True)
actions('PABSB PABSD PABSW', (MMX, MMX), (MMX, Mem), pabs='vector')
actions('PACKSSDW PACKSSWB PACKUSDW PACKUSWB', (XMM, Mem), (XMM, XMM),
        mxmmpack='shuffle', fuse_vector_load=True)
actions(
        'PACKSSDW PACKSSWB PACKUSWB PHADDD PHADDSW PHSUBD PHSUBSW PHSUBW PMADDWD PSHUFB',
        (MMX, Mem))
actions('PADDB PADDD PADDQ PADDW', (MMX, MMX), (MMX, Mem),
        packed_add='vector')
actions('PADDB PADDD PADDQ PADDW', (XMM, Mem), (XMM, XMM),
        packed_add='vector_add', fuse_vector_load=True)
actions('PADDSB PADDSW PADDUSB PADDUSW', (MMX, MMX), (MMX, Mem),
        (XMM, Mem), (XMM, XMM), packed_add='vector', fuse_vector_load=True)
actions('PALIGNR', (MMX, MMX, Imm), (MMX, Mem, Imm), mpalignr='vector')
actions('PALIGNR', (XMM, Mem, Imm), (XMM, XMM, Imm),
        mxmmpalignr='shuffle')
actions('PAND', (MMX, MMX), (MMX, Mem), (XMM, Mem), (XMM, XMM),
        packed_and='vector', fuse_vector_load=True)
actions('PANDN', (MMX, MMX), (MMX, Mem), (XMM, Mem), (XMM, XMM),
        packed_andnot='vector', fuse_vector_load=True)
actions('PAUSE', (), pause_enter='alu', pause_exit='alu')
actions('PAVGB PAVGW', (MMX, MMX), (MMX, Mem), (XMM, Mem), (XMM, XMM),
        packed_average='vector', fuse_vector_load=True)
actions('PCLMULQDQ', (XMM, Mem, Imm), (XMM, XMM, Imm),
        pclmulqdq='vector')
actions('PCMPEQB PCMPEQD PCMPEQW PCMPGTB PCMPGTD PCMPGTW', (MMX, MMX),
        (MMX, Mem), (XMM, Mem), (XMM, XMM), packed_compare='vector', fuse_vector_load=True)
actions('PCMPGTQ', (XMM, Mem), (XMM, XMM),
        packed_compare='vector', fuse_vector_load=True)
actions('PCMPEQQ', (XMM, Mem), (XMM, XMM),
        packed_compare='vector')
actions('PDEP', (Reg, Reg, Mem), (Reg, Reg, Reg), pdepvalue='alu')
actions('PEXT', (Reg, Reg, Mem), (Reg, Reg, Reg), pextvalue='alu')
actions('PEXTRB PEXTRD PEXTRQ PEXTRW', (Reg, XMM, Imm),
        mov2int='vector')
actions('PHADDW', (MMX, MMX), (MMX, Mem), mmphaddeven='shuffle',
        mmphaddodd='shuffle', mmphaddsum='mmx_state')
actions('PHADDD PHADDSW PHADDW PHSUBD PHSUBSW PHSUBW', (XMM, Mem),
        (XMM, XMM), phaddeven='shuffle', phaddodd='shuffle',
        phaddsum='vector_add')
actions('PINSRW', (MMX, Mem, Imm), mov2fp='vector')
actions('PMADDUBSW', (MMX, MMX), (MMX, Mem), (XMM, Mem), (XMM, XMM),
        packed_multiply_add='vector')
actions('PMADDWD', (XMM, Mem), (XMM, XMM), mxmmpmaddwd='vector', fuse_vector_load=True)
actions('PMAXSB PMAXSD PMAXUD PMAXUW', (XMM, Mem), (XMM, XMM),
        packed_max='vector', fuse_vector_load=True)
actions('PMAXSW PMAXUB', (MMX, MMX), (MMX, Mem), (XMM, Mem), (XMM, XMM),
        packed_max='vector', fuse_vector_load=True)
actions('PMINSB PMINSD PMINUD PMINUW', (XMM, Mem), (XMM, XMM),
        packed_min='vector', fuse_vector_load=True)
actions('PMINSW PMINUB', (MMX, MMX), (MMX, Mem), (XMM, Mem), (XMM, XMM),
        packed_min='vector', fuse_vector_load=True)
actions('PMULHRSW', (MMX, MMX), (MMX, Mem), (XMM, Mem), (XMM, XMM),
        packed_multiply_round='vector')
actions('PMULLD', (XMM, Mem), (XMM, XMM), packed_multiply_low32='vector', fuse_vector_load=True)
actions('PMULHUW PMULHW PMULLW PMULUDQ', (MMX, MMX), (MMX, Mem),
        (XMM, Mem), (XMM, XMM), packed_multiply='vector', fuse_vector_load=True)
actions('POPCNT', (Reg, Mem), (Reg, Reg), popcnt='alu')
actions('POR', (MMX, MMX), (MMX, Mem), (XMM, Mem), (XMM, XMM),
        packed_or='vector', fuse_vector_load=True)
actions('PSADBW', (MMX, MMX), (MMX, Mem), packed_sad='vector')
actions('PSADBW', (XMM, Mem), (XMM, XMM), xmm_sad='vector', fuse_vector_load=True)
actions('PSHUFB', (XMM, Mem), (XMM, XMM), mxmmpshufb='shuffle')
actions('PSHUFD SHUFPD SHUFPS', (XMM, Mem, Imm), (XMM, XMM, Imm),
        mxmmshuffle='shuffle')
actions('PSHUFHW PSHUFLW', (XMM, Mem, Imm), (XMM, XMM, Imm),
        mxmmwordshuffle='shuffle')
actions('PSHUFW', (MMX, MMX, Imm), (MMX, Mem, Imm), shuffle='shuffle')
actions('PSIGNB PSIGND PSIGNW', (MMX, MMX), (MMX, Mem), (XMM, Mem),
        (XMM, XMM), packed_sign='vector')
actions('PSLLDQ', (XMM, Imm), mxmmshlbytes='shuffle')
actions('PSLLD PSLLQ PSLLW', (MMX, Imm), packed_shift_left_immediate='vector')
actions('PSLLD PSLLQ PSLLW', (XMM, Imm), xmm_shift_left_immediate='vector')
actions('PSLLD PSLLQ PSLLW', (MMX, MMX), (MMX, Mem),
        packed_shift_left='vector')
actions('PSLLD PSLLQ PSLLW', (XMM, Mem), xmm_shift_left='vector', fuse_vector_load=True)
actions('PSLLD PSLLQ PSLLW', (XMM, XMM), mxmmshiftcount='shuffle',
        xmm_shift_left='vector')
actions('PSRAD PSRAW', (MMX, Imm), packed_shift_arithmetic_immediate='vector')
actions('PSRAD PSRAW', (XMM, Imm), xmm_shift_arithmetic_immediate='vector')
actions('PSRAD PSRAW', (MMX, MMX), (MMX, Mem),
        packed_shift_arithmetic='vector')
actions('PSRAD PSRAW', (XMM, Mem), xmm_shift_arithmetic='vector', fuse_vector_load=True)
actions('PSRAD PSRAW', (XMM, XMM), mxmmshiftcount='shuffle',
        xmm_shift_arithmetic='vector')
actions('PSRLDQ', (XMM, Imm), mxmmshrbytes='shuffle')
actions('PSRLD PSRLQ PSRLW', (MMX, Imm), packed_shift_right_immediate='vector')
actions('PSRLD PSRLQ PSRLW', (XMM, Imm), xmm_shift_right_immediate='vector')
actions('PSRLD PSRLQ PSRLW', (MMX, MMX), (MMX, Mem),
        packed_shift_right='vector')
actions('PSRLD PSRLQ PSRLW', (XMM, Mem), xmm_shift_right='vector', fuse_vector_load=True)
actions('PSRLD PSRLQ PSRLW', (XMM, XMM), mxmmshiftcount='shuffle',
        xmm_shift_right='vector')
actions('PSUBB PSUBD PSUBQ PSUBSB PSUBSW PSUBUSB PSUBUSW PSUBW',
        (MMX, MMX), (MMX, Mem), (XMM, Mem), (XMM, XMM),
        packed_sub='vector', fuse_vector_load=True)
actions('PUNPCKHBW PUNPCKHDQ PUNPCKHWD PUNPCKLBW PUNPCKLDQ PUNPCKLWD',
        (MMX, MMX), (MMX, Mem), (XMM, Mem), (XMM, XMM),
        packed_unpack='shuffle', fuse_vector_load=True)
actions('PUNPCKHQDQ PUNPCKLQDQ', (XMM, Mem), (XMM, XMM),
        packed_unpack='shuffle', fuse_vector_load=True)
actions('PXOR', (MMX, MMX), (MMX, Mem), (XMM, Mem), (XMM, XMM),
        packed_xor='vector', fuse_vector_load=True)
actions('RCL', (Reg, One), carry_input='alu', rclonevalue='alu',
        rotateflagsimm='alu')
actions('RCPSS', (XMM, Mem), (XMM, XMM), mrcp='vector')
actions('RCR', (Reg, One), carry_input='alu', rcronevalue='alu',
        rotateflagsimm='alu')
actions('ROL', (Mem, Imm), rolvaluei='alu', rotateflagsimm='alu', **UNSPLIT)
actions('ROL', (Reg, Imm), roli='alu')
actions('ROL', (Reg, One), rolvaluei='alu', rotateflagsimm='alu')
actions('ROL', (Mem, Reg), rolvalue='alu', rotateflags='alu', **UNSPLIT)
actions('ROL', (Reg, Reg), rolvalue='alu', rotateflags='alu')
actions('ROR', (Mem, Imm), rorvaluei='alu', rotateflagsimm='alu', **UNSPLIT)
actions('ROR', (Reg, Imm), rori='alu')
actions('ROR', (Reg, One), rorvaluei='alu', rotateflagsimm='alu')
actions('ROR', (Mem, Reg), rorvalue='alu', rotateflags='alu', **UNSPLIT)
actions('ROR', (Reg, Reg), rorvalue='alu', rotateflags='alu')
actions('RORX', (Reg, Mem, Imm), (Reg, Reg, Imm), rorxvaluei='alu')
actions('RSQRTSS', (XMM, Mem), (XMM, XMM), mrsqrtlow='vector')
actions('SAR', (Mem, Imm), srai='alu', **UNSPLIT)
actions('SAR', (Reg, Imm), (Reg, One), srai='alu')
actions('SARX', (Reg, Mem, Reg), (Reg, Reg, Reg), sarxvalue='alu')
actions('SBB', (Mem, Imm), memory_store='store_address',
        sbb_data_immediate='alu', sbb_flags_immediate='alu', **RMW)
actions('SBB', (Reg, Imm), integer_sbb_immediate='alu')
actions('SBB', (Mem, Reg), carry_input='alu', sbb_data='alu',
        sbb_flags='alu', **RMW)
actions('SBB', (Reg, Mem), (Reg, Reg), integer_sbb='alu')
actions('SETB', (Mem,), setbvalue='alu', **WRITE)
actions('SETB', (Reg,), setbvalue='alu')
actions('SETBE', (Mem,), conditionbe='alu', setcondition='alu', **WRITE)
actions('SETBE', (Reg,), conditionbe='alu', setcondition='alu')
actions('SETL', (Mem,), setlvalue='alu', **WRITE)
actions('SETL', (Reg,), setlvalue='alu')
actions('SETLE', (Mem,), setlevalue='alu', **WRITE)
actions('SETLE', (Reg,), setlevalue='alu')
actions('SETNB', (Mem,), setnbvalue='alu', **WRITE)
actions('SETNB', (Reg,), setnbvalue='alu')
actions('SETNBE', (Mem,), conditionnbe='alu', setcondition='alu', **WRITE)
actions('SETNBE', (Reg,), conditionnbe='alu', setcondition='alu')
actions('SETNL', (Mem,), setnlvalue='alu', **WRITE)
actions('SETNL', (Reg,), setnlvalue='alu')
actions('SETNLE', (Mem,), setnlevalue='alu', **WRITE)
actions('SETNLE', (Reg,), setnlevalue='alu')
actions('SETNO', (Mem,), setnovalue='alu', **WRITE)
actions('SETNO', (Reg,), setnovalue='alu')
actions('SETNP', (Mem,), setnpvalue='alu', **WRITE)
actions('SETNP', (Reg,), setnpvalue='alu')
actions('SETNS', (Mem,), setnsvalue='alu', **WRITE)
actions('SETNS', (Reg,), setnsvalue='alu')
actions('SETNZ', (Mem,), setnzvalue='alu', **WRITE)
actions('SETNZ', (Reg,), setnzvalue='alu')
actions('SETO', (Mem,), setovalue='alu', **WRITE)
actions('SETO', (Reg,), setovalue='alu')
actions('SETP', (Mem,), setpvalue='alu', **WRITE)
actions('SETP', (Reg,), setpvalue='alu')
actions('SETS', (Mem,), setsvalue='alu', **WRITE)
actions('SETS', (Reg,), setsvalue='alu')
actions('SETZ', (Mem,), setzvalue='alu', **WRITE)
actions('SETZ', (Reg,), setzvalue='alu')
actions('SHL', (Mem, Imm), slli='alu', **UNSPLIT)
actions('SHL', (Reg, Imm), (Reg, One), slli='alu')
actions('SAR SHL SHR', (Mem, Reg), **UNSPLIT)
actions('SHLD', (Reg, Reg, Imm), sldimmediate='double_shift')
actions('SHLX', (Reg, Mem, Reg), (Reg, Reg, Reg), shlxvalue='alu')
actions('SHR', (Mem, Imm), srli='alu', **UNSPLIT)
actions('SHR', (Reg, Imm), (Reg, One), srli='alu')
actions('SHLD SHRD', (Mem, Reg, Imm), **UNSPLIT)
actions('SHRX', (Reg, Mem, Reg), (Reg, Reg, Reg), shrxvalue='alu')
actions('SQRTPD SQRTPS', (XMM, Mem), (XMM, XMM), mxmmsqrtf='fp_divider', fuse_vector_load=True)
actions('SQRTSD', (XMM, Mem), (XMM, XMM), mxmmsqrtd='fp_divider', fuse_vector_load=True)
actions('SQRTSS', (XMM, Mem), (XMM, XMM), mxmmsqrtss='fp_divider', fuse_vector_load=True)
actions('STMXCSR', (Mem,), mov='integer_alu', rdval='integer_alu')
actions('SUB', (Mem, Imm), integer_sub_immediate='alu', **RMW)
actions('SUB', (Reg, Imm), integer_sub_immediate='alu')
actions('SUB', (Mem, Reg), integer_sub='alu', **RMW)
actions('SUB', (Reg, Mem), (Reg, Reg), integer_sub='alu')
actions('SUBPD SUBPS', (XMM, Mem), (XMM, XMM),
        mxmmsubf='fp_pipeline', fuse_vector_load=True)
actions('HSUBPD HSUBPS', (XMM, Mem), (XMM, XMM),
        mxmmsubf='fp_pipeline')
actions('SUBSD SUBSS', (XMM, Mem), (XMM, XMM), mxmmsubs='fp_pipeline', fuse_vector_load=True)
actions('SUB_LOCK', (Mem, Imm), integer_sub='alu',
        integer_sub_immediate='alu', **UNSPLIT)
actions('SUB_LOCK', (Mem, Reg), integer_sub='alu', **UNSPLIT)
actions('TEST', (Reg, Imm), test_flags_immediate='alu')
actions('TEST', (Mem, Reg), memory_read='load', test_flags='alu')
actions('TEST', (Reg, Reg), test_flags='alu')
actions('TZCNT', (Reg, Mem), (Reg, Reg), tzcntvalue='alu')
actions('COMISD COMISS UCOMISD UCOMISS', (XMM, Mem), (XMM, XMM),
        mcmpf2rf='vector')
actions('XADD', (Reg, Reg), integer_add='alu', mov='alu')
actions('XOR', (Mem, Imm), integer_xor='alu',
        integer_xor_immediate='alu', **UNSPLIT)
actions('XOR', (Reg, Imm), integer_xor_immediate='alu')
actions('XOR', (Mem, Reg), integer_xor='alu', **RMW)
actions('XOR', (Reg, Mem), (Reg, Reg), integer_xor='alu')
actions('XORPD XORPS', (XMM, Mem), (XMM, XMM), packed_xor='vector', fuse_vector_load=True)


def specialize(env, kind, name, args):
    if kind == "Direct":
        return env["specializeInst"](name, list(args), env["EmulEnv"]())
    if kind == "Bswap":
        return env["specializeOrderedBswap"]()
    if kind == "Scalar":
        return env["specializeScalar"](name, list(args))
    if kind in ("VectorImmediate", "VectorShift"):
        return env["specializeOrderedVectorBinary"](
            name, immediate=kind == "VectorImmediate", shift=kind == "VectorShift")
    return env["specializeOrdered" + kind](name)


def emit(env):
    blocks = env["OutputBlocks"]()
    for key, definition in constructors.items():
        part = specialize(env, *definition)
        body = part.decode_block
        part.decode_block = ""
        blocks.append(part)
        blocks.decoder_output += (
            f"static StaticInstPtr build_{key}(const ExtMachInst &machInst) {{\n"
            + body + "\n    GEM5_UNREACHABLE;\n}\n")
    blocks.decoder_output += """
StaticInstPtr
buildFamily(const ExtMachInst &machInst)
{
    using Builder = StaticInstPtr (*)(const ExtMachInst &);
    static constexpr Builder builders[] = {
#include "arch/x86/xed_builders.inc"
    };
    static_assert(std::size(builders) == XED_IFORM_LAST);
    const auto builder = builders[machInst.iform];
    return builder ? builder(machInst) : nullptr;
}
"""
    return blocks.makeList()


# These aliases have no guest implementation. Segment-register MOV uses the
# privileged/segment checks in the ISA decoder instead of the GPR template.
UNSUPPORTED = {"FSTP_X87_ST0_DFD0", "FSTP_X87_ST0_DFD1"}


def operand_kind(fields):
    name, visibility, _, nonterminal, register = fields
    if name.startswith("MEM") or name == "AGEN":
        return Mem
    if name.startswith("IMM"):
        return Imm if visibility == "EXPLICIT" else One
    for bank, kind in (("MMX", MMX), ("XMM", XMM)):
        if nonterminal.startswith(bank) or register.startswith(bank):
            return kind
    if name.startswith("REG") and not nonterminal.startswith(
            ("YMM", "ZMM", "X87", "SEG")):
        return Reg
    return None


class Operand(NamedTuple):
    kind: int | None
    width: str
    implicit: bool


def timing_families(key, signature, operands):
    """Apply the iclass defaults, then narrower operand families in order."""
    if key in ("DEC", "NEG") and signature == (Mem,):
        yield key + "_MEMORY"
        return
    yield key
    if key == "MULX" and operands[0].width == "D":
        yield "MULX_32"
    if signature in ((MMX, Mem), (MMX, MMX)):
        yield "MMX"
        if key in ("PADDSB", "PADDSW", "PADDUSB", "PADDUSW",
                   "PSUBSB", "PSUBSW", "PSUBUSB", "PSUBUSW"):
            yield "MMX_SATURATING"
        if signature[1] == MMX:
            yield "MMX_REGISTER"


def catalog(rows):
    forms = {}
    for row in rows:
        node, index, form, key, isa, *operands = row.split()
        args = tuple(Operand(operand_kind(op), op[2], op[1] == "IMPLICIT")
                     for op in (item.split(":") for item in operands)
                     if op[1] != "SUPPRESSED")
        signature = tuple(op.kind for op in args)
        roles = None
        builder = None
        if (not isa.startswith("APX") and form not in UNSUPPORTED and
                not (key == "MOV" and None in signature)):
            builder = key if key in constructors else None
            if choices := contracts.get((key, signature)):
                applicable = [roles for test, roles in choices if not test or test(args)]
                if len(applicable) != 1:
                    raise ValueError(f"{form} has {len(applicable)} action contracts")
                roles = applicable[0]
            if key in variants:
                matches = [symbol for test, symbol in variants[key] if test(args)]
                if len(matches) != 1:
                    raise ValueError(f"{form} has {len(matches)} matching constructors")
                builder = matches[0]
        families = tuple(timing_families(key, signature, args)) if roles else ()
        entry = (form, families, roles, builder)
        if forms.setdefault(int(index), entry) != entry:
            raise ValueError(f"ambiguous XED form {form} at node {node}")
    missing = constructors.keys() - {entry[3] for entry in forms.values()}
    if missing:
        raise ValueError(f"unused constructors {sorted(missing)}")
    missing = UNSUPPORTED - {entry[0] for entry in forms.values()}
    if missing:
        raise ValueError(f"unknown XED overrides {sorted(missing)}")
    return forms


def generate(table, builders, actions):
    with Path(table).open() as rows:
        forms = catalog(rows)
    with Path(builders).open("w") as out, Path(actions).open("w") as py:
        print("CATALOG = {", file=py)
        for index in range(max(forms) + 1):
            form, families, roles, builder = forms.get(index, (None,) * 4)
            print(f"build_{builder}," if builder else "nullptr,", file=out)
            if roles is not None:
                print(f"    {form!r}: ({families!r}, {roles!r}),", file=py)
        print("}", file=py)


if __name__ == "__main__":
    generate(*sys.argv[1:])
