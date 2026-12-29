# SPDX-License-Identifier: BSD-3-Clause
"""Lower the declared memory actions to the corresponding ISA templates."""

from families import MMX, XMM, Imm, Mem, Reg, contracts, fused_vector_loads


def blocks(names, *operands):
    # M and P use the same policy for base/index and IP-relative addresses.
    return {name + "_" + args.replace("@", address)
            for name in names for args in operands for address in ("M", "P")}


# Fixed-size ordinary writes can expose address and data separately.
# Store-exclusive and conditional microcode retain their own semantics.
SPLIT_STORES = {"PUSH_R"}
SPLIT_STORES |= blocks("FST FSTP STMXCSR PUSH".split(), "@")
SPLIT_STORES |= blocks("XADD CMPXCHG".split(), "@_R")
SPLIT_STORES |= blocks(["MOVSD"], "@_XMM")
for (key, signature), choices in contracts.items():
    if not any("memory_store_data" in roles for _, roles in choices):
        continue
    suffix = {(Mem,): "@", (Mem, Reg): "@_R", (Mem, Imm): "@_I",
              (Mem, MMX): "@_MMX", (Mem, XMM): "@_XMM"}[signature]
    SPLIT_STORES |= blocks([key], suffix)

# These flag-producing immediate templates already split the computation.
SPLIT_STORES -= {"ADC_M_I", "SBB_M_I"}

MEMORY = blocks(fused_vector_loads, "XMM_@")
MEMORY |= blocks("ADC ADD AND CMP IMUL MOV MOVSXD OR SBB SUB XOR".split(), "R_@")
MEMORY |= blocks(["IMUL"], "R_@_I")
MEMORY |= blocks(["MOVSX", "MOVZX"], "B_R_@", "W_R_@")
MEMORY |= blocks(["CMP", "TEST"], "@_I", "@_R")
MEMORY |= blocks(["MOV"], "@_R")
MEMORY |= blocks("FADD1 FADD2 FDIV1 FDIV2 FMUL1 FMUL2 FSUB1 FSUB2 FST".split(), "@")
MEMORY |= {block for block in SPLIT_STORES if block.endswith(("_XMM", "_MMX"))}

FIRST_PAIR = (blocks(["CVTSD2SS"], "XMM_@") |
              blocks(["MULX"], "D_R_@", "R_@") | blocks(["FSTP"], "@"))
STACK = {"PUSH_R", "POP_R", "POP_R_DIRECT", "POP_R_RSP"}


def layout(name, members):
    if name in FIRST_PAIR:
        if members < 2:
            raise ValueError(f"{name}: incomplete load or store pair")
        return "FirstPair"
    if name in MEMORY or name in STACK:
        if not 1 <= members <= 3:
            raise ValueError(f"{name}: invalid fused group length {members}")
        return "Memory" if name in MEMORY else "Stack"
    return "Separate"


def lower_stores(block, operations):
    if block.name not in SPLIT_STORES:
        return
    stores = [i for i, op in enumerate(block.microops)
              if op.mnemonic in ("st", "strip", "stfp", "stfprip",
                                 "stfpxmm", "stfpxmmrip", "stfp87", "stfp87rip")]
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
    elif store.mnemonic in ("stfp87", "stfp87rip"):
        data = operations["storedata87"](store.data, dataSize=store.dataSize)
    else:
        data = operations["storedata"](store.data, dataSize=store.dataSize)
    data.mnemonic = data.base_mnemonic
    # A label on the original write enters at address generation. Each
    # member is still restartable at its own micro-PC.
    store.micropc = index
    block.microops[index:index + 1] = [address, data]
    for i, op in enumerate(block.microops):
        op.micropc = i
