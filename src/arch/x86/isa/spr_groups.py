# SPDX-License-Identifier: BSD-3-Clause
"""SPR grouping policy keyed by the exact functional expansion."""
GROUPS = {}

for block in """
CVTSD2SS_XMM_M CVTSD2SS_XMM_P MULX_D_R_M MULX_D_R_P MULX_R_M MULX_R_P
""".split():
    if block in GROUPS:
        raise ValueError(f"duplicate SPR layout for {block}")
    GROUPS[block] = "FirstPair"

for block in """
ADC_R_M ADC_R_P ADDPD_XMM_M ADDPD_XMM_P ADDPS_XMM_M ADDPS_XMM_P ADDSD_XMM_M ADDSD_XMM_P
ADDSS_XMM_M ADDSS_XMM_P ADDSUBPD_XMM_M ADDSUBPD_XMM_P ADDSUBPS_XMM_M ADDSUBPS_XMM_P
ADD_R_M ADD_R_P ANDNPD_XMM_M ANDNPD_XMM_P ANDNPS_XMM_M ANDNPS_XMM_P ANDPD_XMM_M
ANDPD_XMM_P ANDPS_XMM_M ANDPS_XMM_P AND_R_M AND_R_P CMP_M_I CMP_M_R CMP_P_I CMP_P_R
CMP_R_M CMP_R_P DIVPD_XMM_M DIVPD_XMM_P DIVPS_XMM_M DIVPS_XMM_P DIVSD_XMM_M DIVSD_XMM_P
DIVSS_XMM_M DIVSS_XMM_P IMUL_R_M IMUL_R_M_I IMUL_R_P IMUL_R_P_I MOVAPD_M_XMM
MOVAPD_P_XMM MOVAPS_M_XMM MOVAPS_P_XMM MOVDQA_M_XMM MOVDQA_P_XMM MOVDQU_M_XMM
MOVDQU_P_XMM MOVHPD_XMM_M MOVHPD_XMM_P MOVHPS_XMM_M MOVHPS_XMM_P MOVLPD_XMM_M
MOVLPD_XMM_P MOVLPS_XMM_M MOVLPS_XMM_P MOVNTDQ_M_XMM MOVNTDQ_P_XMM MOVNTPD_M_XMM
MOVNTPD_P_XMM MOVNTPS_M_XMM MOVNTPS_P_XMM MOVNTQ_M_MMX MOVNTQ_P_MMX MOVSD_M_XMM
MOVSD_P_XMM MOVSS_M_XMM MOVSS_P_XMM MOVSXD_R_M MOVSXD_R_P MOVSX_B_R_M MOVSX_B_R_P
MOVSX_W_R_M MOVSX_W_R_P MOVUPD_M_XMM MOVUPD_P_XMM MOVUPS_M_XMM MOVUPS_P_XMM MOVZX_B_R_M
MOVZX_B_R_P MOVZX_W_R_M MOVZX_W_R_P MOV_M_R MOV_P_R MOV_R_M MOV_R_P MULPD_XMM_M
MULPD_XMM_P MULPS_XMM_M MULPS_XMM_P MULSD_XMM_M MULSD_XMM_P MULSS_XMM_M MULSS_XMM_P
ORPD_XMM_M ORPD_XMM_P ORPS_XMM_M ORPS_XMM_P OR_R_M OR_R_P PACKSSDW_XMM_M PACKSSDW_XMM_P
PACKSSWB_XMM_M PACKSSWB_XMM_P PACKUSDW_XMM_M PACKUSDW_XMM_P PACKUSWB_XMM_M
PACKUSWB_XMM_P PADDB_XMM_M PADDB_XMM_P PADDD_XMM_M PADDD_XMM_P PADDQ_XMM_M PADDQ_XMM_P
PADDSB_XMM_M PADDSB_XMM_P PADDSW_XMM_M PADDSW_XMM_P PADDUSB_XMM_M PADDUSB_XMM_P
PADDUSW_XMM_M PADDUSW_XMM_P PADDW_XMM_M PADDW_XMM_P PANDN_XMM_M PANDN_XMM_P PAND_XMM_M
PAND_XMM_P PAVGB_XMM_M PAVGB_XMM_P PAVGW_XMM_M PAVGW_XMM_P PCMPEQB_XMM_M PCMPEQB_XMM_P
PCMPEQD_XMM_M PCMPEQD_XMM_P PCMPEQW_XMM_M PCMPEQW_XMM_P PCMPGTB_XMM_M PCMPGTB_XMM_P
PCMPGTD_XMM_M PCMPGTD_XMM_P PCMPGTQ_XMM_M PCMPGTQ_XMM_P PCMPGTW_XMM_M PCMPGTW_XMM_P
PMADDWD_XMM_M PMADDWD_XMM_P PMAXSB_XMM_M PMAXSB_XMM_P PMAXSD_XMM_M PMAXSD_XMM_P
PMAXSW_XMM_M PMAXSW_XMM_P PMAXUB_XMM_M PMAXUB_XMM_P PMAXUD_XMM_M PMAXUD_XMM_P
PMAXUW_XMM_M PMAXUW_XMM_P PMINSB_XMM_M PMINSB_XMM_P PMINSD_XMM_M PMINSD_XMM_P
PMINSW_XMM_M PMINSW_XMM_P PMINUB_XMM_M PMINUB_XMM_P PMINUD_XMM_M PMINUD_XMM_P
PMINUW_XMM_M PMINUW_XMM_P PMULHUW_XMM_M PMULHUW_XMM_P PMULHW_XMM_M PMULHW_XMM_P
PMULLD_XMM_M PMULLD_XMM_P PMULLW_XMM_M PMULLW_XMM_P PMULUDQ_XMM_M PMULUDQ_XMM_P
POR_XMM_M POR_XMM_P PSADBW_XMM_M PSADBW_XMM_P PSLLD_XMM_M PSLLD_XMM_P PSLLQ_XMM_M
PSLLQ_XMM_P PSLLW_XMM_M PSLLW_XMM_P PSRAD_XMM_M PSRAD_XMM_P PSRAW_XMM_M PSRAW_XMM_P
PSRLD_XMM_M PSRLD_XMM_P PSRLQ_XMM_M PSRLQ_XMM_P PSRLW_XMM_M PSRLW_XMM_P PSUBB_XMM_M
PSUBB_XMM_P PSUBD_XMM_M PSUBD_XMM_P PSUBQ_XMM_M PSUBQ_XMM_P PSUBSB_XMM_M PSUBSB_XMM_P
PSUBSW_XMM_M PSUBSW_XMM_P PSUBUSB_XMM_M PSUBUSB_XMM_P PSUBUSW_XMM_M PSUBUSW_XMM_P
PSUBW_XMM_M PSUBW_XMM_P PUNPCKHBW_XMM_M PUNPCKHBW_XMM_P PUNPCKHDQ_XMM_M PUNPCKHDQ_XMM_P
PUNPCKHQDQ_XMM_M PUNPCKHQDQ_XMM_P PUNPCKHWD_XMM_M PUNPCKHWD_XMM_P PUNPCKLBW_XMM_M
PUNPCKLBW_XMM_P PUNPCKLDQ_XMM_M PUNPCKLDQ_XMM_P PUNPCKLQDQ_XMM_M PUNPCKLQDQ_XMM_P
PUNPCKLWD_XMM_M PUNPCKLWD_XMM_P PXOR_XMM_M PXOR_XMM_P SBB_R_M SBB_R_P SQRTPD_XMM_M
SQRTPD_XMM_P SQRTPS_XMM_M SQRTPS_XMM_P SQRTSD_XMM_M SQRTSD_XMM_P SQRTSS_XMM_M
SQRTSS_XMM_P SUBPD_XMM_M SUBPD_XMM_P SUBPS_XMM_M SUBPS_XMM_P SUBSD_XMM_M SUBSD_XMM_P
SUBSS_XMM_M SUBSS_XMM_P SUB_R_M SUB_R_P TEST_M_I TEST_M_R TEST_P_I TEST_P_R XORPD_XMM_M
XORPD_XMM_P XORPS_XMM_M XORPS_XMM_P XOR_R_M XOR_R_P
""".split():
    if block in GROUPS:
        raise ValueError(f"duplicate SPR layout for {block}")
    GROUPS[block] = "Memory"

for block in """
POP_R POP_R_DIRECT POP_R_RSP PUSH_R
""".split():
    if block in GROUPS:
        raise ValueError(f"duplicate SPR layout for {block}")
    GROUPS[block] = "Stack"


def layout(name, members):
    kind = GROUPS.get(name, "Separate")
    if ((kind in ("Stack", "Memory") and not 1 <= members <= 3)
            or (kind == "FirstPair" and members < 2)):
        raise ValueError(f"invalid SPR grouping for {name} ({members} members)")
    return kind


# One architectural store. SPR sends the address and data independently
# for these expansions. The two members still share a single SQ entry.
SPLIT_STORES = frozenset("""
ADC_M_R ADC_P_I ADC_P_R ADD_M_I ADD_M_R ADD_P_I ADD_P_R AND_M_R AND_P_R CMPXCHG_M_R
CMPXCHG_P_R DEC_M DEC_P INC_M INC_P MOVAPD_M_XMM MOVAPD_P_XMM MOVAPS_M_XMM MOVAPS_P_XMM
MOVDQA_M_XMM MOVDQA_P_XMM MOVDQU_M_XMM MOVDQU_P_XMM MOVNTDQ_M_XMM MOVNTDQ_P_XMM
MOVNTPD_M_XMM MOVNTPD_P_XMM MOVNTPS_M_XMM MOVNTPS_P_XMM MOVNTQ_M_MMX MOVNTQ_P_MMX
MOVSD_M_XMM MOVSD_P_XMM MOVSS_M_XMM MOVSS_P_XMM MOVUPD_M_XMM MOVUPD_P_XMM MOVUPS_M_XMM
MOVUPS_P_XMM MOV_M_R MOV_P_R NEG_M NEG_P NOT_M NOT_P OR_M_R OR_P_R PUSH_M PUSH_P PUSH_R
SBB_M_R SBB_P_I SBB_P_R STMXCSR_M STMXCSR_P SUB_M_R SUB_P_R XADD_M_R XADD_P_R XOR_M_R XOR_P_R
""".split())


def lower_stores(block, operations):
    if block.name not in SPLIT_STORES:
        return
    stores = [i for i, op in enumerate(block.microops)
              if op.mnemonic in ("st", "strip", "stfp", "stfprip",
                                 "stfpxmm", "stfpxmmrip")]
    if len(stores) != 1:
        raise ValueError(f"{block.name}: expected one ordinary store")
    index = stores[0]
    store = block.microops[index]
    address_op = "starip" if store.mnemonic.endswith("rip") else "sta"
    address = operations[address_op](
        store.segment, (store.scale, store.index, store.base), store.disp,
        dataSize=store.dataSize, addressSize=store.addressSize)
    if store.instFlags or address.memFlags != store.memFlags:
        raise ValueError(f"{block.name}: split would discard access attributes")
    if store.mnemonic in ("stfpxmm", "stfpxmmrip"):
        data = operations["storedataxmm"](*store.dataRegisters)
    elif store.mnemonic in ("stfp", "stfprip"):
        data = operations["storedatafp"](store.data, dataSize=store.dataSize)
    else:
        data = operations["storedata"](store.data, dataSize=store.dataSize)
    data.mnemonic = data.base_mnemonic
    # A label on the original write enters at address generation. Each
    # member is still restartable at its own micro-PC.
    store.micropc = index
    block.microops[index:index + 1] = [address, data]
    for i, op in enumerate(block.microops):
        op.micropc = i
