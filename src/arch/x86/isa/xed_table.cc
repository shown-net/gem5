// SPDX-License-Identifier: BSD-3-Clause
// Host build tool. Use the same public XED interface as the decoder.
#include <cstdio>
extern "C" {
#include <xed/xed-interface.h>
}

int
main()
{
    xed_tables_init();
    const auto *table = xed_inst_table_base();
    for (unsigned i = 0; i < XED_MAX_INST_TABLE_NODES; ++i) {
        const auto *inst = table + i;
        const auto form = xed_inst_iform_enum(inst);
        if (form == XED_IFORM_INVALID)
            continue;
        std::printf("%u %u %s %s %s", i, unsigned(form),
            xed_iform_enum_t2str(form), xed_iclass_enum_t2str(
                xed_inst_iclass(inst)),
            xed_isa_set_enum_t2str(xed_inst_isa_set(inst)));
        for (unsigned j = 0; j < xed_inst_noperands(inst); ++j) {
            const auto *op = xed_inst_operand(inst, j);
            std::printf(" %s:%s:%s:%s:%s",
                xed_operand_enum_t2str(xed_operand_name(op)),
                xed_operand_visibility_enum_t2str(
                    xed_operand_operand_visibility(op)),
                xed_operand_width_enum_t2str(xed_operand_width(op)),
                xed_nonterminal_enum_t2str(xed_operand_nonterminal_name(op)),
                xed_reg_enum_t2str(xed_operand_reg(op)));
        }
        std::puts("");
    }
    return std::ferror(stdout);
}
