# SPDX-License-Identifier: BSD-3-Clause
"""SPR action ownership. Form names are exact XED identities, never patterns.

Each entry lists a family, a width in bytes (0 means all), the actions and
their execution resources, and the accepted encodings. A form not listed
here uses its ISA service with no extra timing edges.
"""

# Resolve the short names here. The pool sees the same service name
# whether an operation reaches it via an XED action or an ISA opcode.
ACTION_SERVICES = {
    "convert": "scalar_convert",
    "shuffle": "shuffle",
    "vector_add": "vector_add",
    "multiply": "integer_multiply",
    "double_shift": "double_shift",
    "alu": "integer_alu",
    "vector": "vector_alu",
}
NATIVE = ("load", "store_address", "store_data", "fp_divider", "fp_pipeline",
          "mmx_state", "integer_alu")
ACTION_ONLY = ("scalar_convert", "shuffle", "double_shift")

BINDINGS = (
    ("ADC", 0, {"adcdata": "alu", "adcresultflags": "alu", "carryinput": "alu", "memory_read":
        "load", "memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("ADC_MEMb_GPR8", "ADC_MEMv_GPRv",)),
    ("ADC", 0, {"adcimmdatai": "alu", "adcimmresultflagsi": "alu", "memory_read": "load",
        "memory_store": "store_address", "memory_store_address": "store_address",
        "memory_store_data": "store_data"}, ("ADC_MEMb_IMMb_80r2", "ADC_MEMv_IMMb",
        "ADC_MEMv_IMMz",)),
    ("ADC", 0, {"integer_adc": "alu"}, ("ADC_GPR8_GPR8_10", "ADC_GPR8_GPR8_12",
        "ADC_GPRv_GPRv_11", "ADC_GPRv_GPRv_13",)),
    ("ADC", 0, {"integer_adc": "alu", "memory_read": "load"}, ("ADC_GPR8_MEMb",
        "ADC_GPRv_MEMv",)),
    ("ADC", 0, {"integer_adc_immediate": "alu"}, ("ADC_AL_IMMb", "ADC_GPR8_IMMb_80r2",
        "ADC_GPRv_IMMb", "ADC_GPRv_IMMz",)),
    ("ADCX", 0, {"add_carry": "alu"}, ("ADCX_GPR32d_GPR32d", "ADCX_GPR64q_GPR64q",)),
    ("ADCX", 0, {"add_carry": "alu", "memory_read": "load"}, ("ADCX_GPR32d_MEMd",
        "ADCX_GPR64q_MEMq",)),
    ("ADD", 0, {"integer_add": "alu"}, ("ADD_GPRv_GPRv_01", "ADD_GPRv_GPRv_03",
        "ADD_GPR8_GPR8_00", "ADD_GPR8_GPR8_02",)),
    ("ADD", 0, {"integer_add": "alu", "memory_read": "load"}, ("ADD_GPR8_MEMb",
        "ADD_GPRv_MEMv",)),
    ("ADD", 0, {"integer_add": "alu", "memory_read": "load", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("ADD_MEMb_GPR8", "ADD_MEMv_GPRv",)),
    ("ADD", 0, {"integer_add_immediate": "alu"}, ("ADD_AL_IMMb", "ADD_GPR8_IMMb_80r0",
        "ADD_GPRv_IMMb", "ADD_GPRv_IMMz",)),
    ("ADD", 0, {"integer_add_immediate": "alu", "memory_read": "load", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("ADD_MEMb_IMMb_80r0",
        "ADD_MEMv_IMMb", "ADD_MEMv_IMMz",)),
    ("ADDPD", 0, {"memory_read": "load", "mxmmaddf": "fp_pipeline"}, ("ADDPD_XMMpd_MEMpd",)),
    ("ADDPD", 0, {"mxmmaddf": "fp_pipeline"}, ("ADDPD_XMMpd_XMMpd",)),
    ("ADDPS", 0, {"memory_read": "load", "mxmmaddf": "fp_pipeline"}, ("ADDPS_XMMps_MEMps",)),
    ("ADDPS", 0, {"mxmmaddf": "fp_pipeline"}, ("ADDPS_XMMps_XMMps",)),
    ("ADDSD", 0, {"memory_read": "load", "mxmmadds": "fp_pipeline"}, ("ADDSD_XMMsd_MEMsd",)),
    ("ADDSD", 0, {"mxmmadds": "fp_pipeline"}, ("ADDSD_XMMsd_XMMsd",)),
    ("ADDSS", 0, {"memory_read": "load", "mxmmadds": "fp_pipeline"}, ("ADDSS_XMMss_MEMss",)),
    ("ADDSS", 0, {"mxmmadds": "fp_pipeline"}, ("ADDSS_XMMss_XMMss",)),
    ("ADDSUBPD", 0, {"memory_read": "load", "mxmmaddsubf": "fp_pipeline"},
        ("ADDSUBPD_XMMpd_MEMpd",)),
    ("ADDSUBPD", 0, {"mxmmaddsubf": "fp_pipeline"}, ("ADDSUBPD_XMMpd_XMMpd",)),
    ("ADDSUBPS", 0, {"memory_read": "load", "mxmmaddsubf": "fp_pipeline"},
        ("ADDSUBPS_XMMps_MEMps",)),
    ("ADDSUBPS", 0, {"mxmmaddsubf": "fp_pipeline"}, ("ADDSUBPS_XMMps_XMMps",)),
    ("ADD_LOCK", 0, {"integer_add": "alu", "integer_add_immediate": "alu", "memory_read": "load",
        "memory_store": "store_address"}, ("ADD_LOCK_MEMb_IMMb_80r0", "ADD_LOCK_MEMb_IMMb_82r0",
        "ADD_LOCK_MEMv_IMMb", "ADD_LOCK_MEMv_IMMz",)),
    ("ADD_LOCK", 0, {"integer_add": "alu", "memory_read": "load", "memory_store":
        "store_address"}, ("ADD_LOCK_MEMb_GPR8", "ADD_LOCK_MEMv_GPRv",)),
    ("ADOX", 0, {"add_overflow": "alu"}, ("ADOX_GPR32d_GPR32d", "ADOX_GPR64q_GPR64q",)),
    ("ADOX", 0, {"add_overflow": "alu", "memory_read": "load"}, ("ADOX_GPR32d_MEMd",
        "ADOX_GPR64q_MEMq",)),
    ("AESDEC", 0, {"aesdec": "vector"}, ("AESDEC_XMMdq_XMMdq",)),
    ("AESDEC", 0, {"aesdec": "vector", "memory_read": "load"}, ("AESDEC_XMMdq_MEMdq",)),
    ("AESDECLAST", 0, {"aesdeclast": "vector"}, ("AESDECLAST_XMMdq_XMMdq",)),
    ("AESDECLAST", 0, {"aesdeclast": "vector", "memory_read": "load"},
        ("AESDECLAST_XMMdq_MEMdq",)),
    ("AESENC", 0, {"aesenc": "vector"}, ("AESENC_XMMdq_XMMdq",)),
    ("AESENC", 0, {"aesenc": "vector", "memory_read": "load"}, ("AESENC_XMMdq_MEMdq",)),
    ("AESENCLAST", 0, {"aesenclast": "vector"}, ("AESENCLAST_XMMdq_XMMdq",)),
    ("AESENCLAST", 0, {"aesenclast": "vector", "memory_read": "load"},
        ("AESENCLAST_XMMdq_MEMdq",)),
    ("AESIMC", 0, {"memory_read": "load"}, ("AESIMC_XMMdq_MEMdq",)),
    ("AND", 0, {"integer_and": "alu"}, ("AND_GPR8_GPR8_20", "AND_GPR8_GPR8_22",
        "AND_GPRv_GPRv_21", "AND_GPRv_GPRv_23",)),
    ("AND", 0, {"integer_and": "alu", "integer_and_immediate": "alu", "memory_read": "load",
        "memory_store": "store_address"}, ("AND_MEMb_IMMb_80r4", "AND_MEMv_IMMb",
        "AND_MEMv_IMMz",)),
    ("AND", 0, {"integer_and": "alu", "memory_read": "load"}, ("AND_GPR8_MEMb",
        "AND_GPRv_MEMv",)),
    ("AND", 0, {"integer_and": "alu", "memory_read": "load", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("AND_MEMb_GPR8", "AND_MEMv_GPRv",)),
    ("AND", 0, {"integer_and_immediate": "alu"}, ("AND_AL_IMMb", "AND_GPR8_IMMb_80r4",
        "AND_GPRv_IMMb", "AND_GPRv_IMMz",)),
    ("ANDN", 0, {"andnvalue": "alu"}, ("ANDN_GPR32d_GPR32d_GPR32d",
        "ANDN_GPR64q_GPR64q_GPR64q",)),
    ("ANDN", 0, {"andnvalue": "alu", "memory_read": "load"}, ("ANDN_GPR32d_GPR32d_MEMd",
        "ANDN_GPR64q_GPR64q_MEMq",)),
    ("ANDNPD", 0, {"memory_read": "load", "packed_andnot": "vector"}, ("ANDNPD_XMMxuq_MEMxuq",)),
    ("ANDNPD", 0, {"packed_andnot": "vector"}, ("ANDNPD_XMMxuq_XMMxuq",)),
    ("ANDNPS", 0, {"memory_read": "load", "packed_andnot": "vector"}, ("ANDNPS_XMMxud_MEMxud",)),
    ("ANDNPS", 0, {"packed_andnot": "vector"}, ("ANDNPS_XMMxud_XMMxud",)),
    ("ANDPD", 0, {"memory_read": "load", "packed_and": "vector"}, ("ANDPD_XMMxuq_MEMxuq",)),
    ("ANDPD", 0, {"packed_and": "vector"}, ("ANDPD_XMMxuq_XMMxuq",)),
    ("ANDPS", 0, {"memory_read": "load", "packed_and": "vector"}, ("ANDPS_XMMxud_MEMxud",)),
    ("ANDPS", 0, {"packed_and": "vector"}, ("ANDPS_XMMxud_XMMxud",)),
    ("BEXTR", 0, {"bextrmask": "alu", "bextrshift": "alu"}, ("BEXTR_GPR32d_GPR32d_GPR32d",
        "BEXTR_GPR64q_GPR64q_GPR64q",)),
    ("BEXTR", 0, {"bextrmask": "alu", "bextrshift": "alu", "memory_read": "load"},
        ("BEXTR_GPR32d_MEMd_GPR32d", "BEXTR_GPR64q_MEMq_GPR64q",)),
    ("BLENDPD", 0, {"memory_read": "load"}, ("BLENDPD_XMMdq_MEMdq_IMMb",)),
    ("BLENDPS", 0, {"memory_read": "load"}, ("BLENDPS_XMMdq_MEMdq_IMMb",)),
    ("BLENDVPD", 0, {"memory_read": "load"}, ("BLENDVPD_XMMdq_MEMdq",)),
    ("BLENDVPS", 0, {"memory_read": "load"}, ("BLENDVPS_XMMdq_MEMdq",)),
    ("BLSI", 0, {"blsivalue": "alu"}, ("BLSI_GPR32d_GPR32d", "BLSI_GPR64q_GPR64q",)),
    ("BLSI", 0, {"blsivalue": "alu", "memory_read": "load"}, ("BLSI_GPR32d_MEMd",
        "BLSI_GPR64q_MEMq",)),
    ("BLSMSK", 0, {"blsmskvalue": "alu"}, ("BLSMSK_GPR32d_GPR32d", "BLSMSK_GPR64q_GPR64q",)),
    ("BLSMSK", 0, {"blsmskvalue": "alu", "memory_read": "load"}, ("BLSMSK_GPR32d_MEMd",
        "BLSMSK_GPR64q_MEMq",)),
    ("BLSR", 0, {"blsrvalue": "alu"}, ("BLSR_GPR32d_GPR32d", "BLSR_GPR64q_GPR64q",)),
    ("BLSR", 0, {"blsrvalue": "alu", "memory_read": "load"}, ("BLSR_GPR32d_MEMd",
        "BLSR_GPR64q_MEMq",)),
    ("BSF", 0, {"bsfvalue": "alu"}, ("BSF_GPRv_GPRv",)),
    ("BSF", 0, {"bsfvalue": "alu", "memory_read": "load"}, ("BSF_GPRv_MEMv",)),
    ("BSR", 0, {"bsrvalue": "alu"}, ("BSR_GPRv_GPRv",)),
    ("BSR", 0, {"bsrvalue": "alu", "memory_read": "load"}, ("BSR_GPRv_MEMv",)),
    ("BT", 0, {"btvalue": "alu"}, ("BT_GPRv_GPRv",)),
    ("BT", 0, {"btvaluei": "alu"}, ("BT_GPRv_IMMb",)),
    ("BT", 0, {"btvaluei": "alu", "memory_read": "load"}, ("BT_MEMv_IMMb",)),
    ("BTC", 0, {"btcvalue": "alu"}, ("BTC_GPRv_GPRv",)),
    ("BTC", 0, {"btcvaluei": "alu"}, ("BTC_GPRv_IMMb",)),
    ("BTC", 0, {"btcvaluei": "alu", "memory_read": "load", "memory_store": "store_address"},
        ("BTC_MEMv_IMMb",)),
    ("BTR", 0, {"btrvalue": "alu"}, ("BTR_GPRv_GPRv",)),
    ("BTR", 0, {"btrvaluei": "alu"}, ("BTR_GPRv_IMMb",)),
    ("BTR", 0, {"btrvaluei": "alu", "memory_read": "load", "memory_store": "store_address"},
        ("BTR_MEMv_IMMb",)),
    ("BTS", 0, {"btsvalue": "alu"}, ("BTS_GPRv_GPRv",)),
    ("BTS", 0, {"btsvaluei": "alu"}, ("BTS_GPRv_IMMb",)),
    ("BTS", 0, {"btsvaluei": "alu", "memory_read": "load", "memory_store": "store_address"},
        ("BTS_MEMv_IMMb",)),
    ("BZHI", 0, {"bzhivalue": "alu"}, ("BZHI_GPR32d_GPR32d_GPR32d",
        "BZHI_GPR64q_GPR64q_GPR64q",)),
    ("BZHI", 0, {"bzhivalue": "alu", "memory_read": "load"}, ("BZHI_GPR32d_MEMd_GPR32d",
        "BZHI_GPR64q_MEMq_GPR64q",)),
    ("CMOVB", 0, {"cmovbvalue": "alu"}, ("CMOVB_GPRv_GPRv",)),
    ("CMOVB", 0, {"cmovbvalue": "alu", "memory_read": "load"}, ("CMOVB_GPRv_MEMv",)),
    ("CMOVBE", 0, {"cmovcondition": "alu", "conditionbe": "alu"}, ("CMOVBE_GPRv_GPRv",)),
    ("CMOVBE", 0, {"cmovcondition": "alu", "conditionbe": "alu", "memory_read": "load"},
        ("CMOVBE_GPRv_MEMv",)),
    ("CMOVL", 0, {"cmovlvalue": "alu"}, ("CMOVL_GPRv_GPRv",)),
    ("CMOVL", 0, {"cmovlvalue": "alu", "memory_read": "load"}, ("CMOVL_GPRv_MEMv",)),
    ("CMOVLE", 0, {"cmovlevalue": "alu"}, ("CMOVLE_GPRv_GPRv",)),
    ("CMOVLE", 0, {"cmovlevalue": "alu", "memory_read": "load"}, ("CMOVLE_GPRv_MEMv",)),
    ("CMOVNB", 0, {"cmovnbvalue": "alu"}, ("CMOVNB_GPRv_GPRv",)),
    ("CMOVNB", 0, {"cmovnbvalue": "alu", "memory_read": "load"}, ("CMOVNB_GPRv_MEMv",)),
    ("CMOVNBE", 0, {"cmovcondition": "alu", "conditionnbe": "alu"}, ("CMOVNBE_GPRv_GPRv",)),
    ("CMOVNBE", 0, {"cmovcondition": "alu", "conditionnbe": "alu", "memory_read": "load"},
        ("CMOVNBE_GPRv_MEMv",)),
    ("CMOVNL", 0, {"cmovnlvalue": "alu"}, ("CMOVNL_GPRv_GPRv",)),
    ("CMOVNL", 0, {"cmovnlvalue": "alu", "memory_read": "load"}, ("CMOVNL_GPRv_MEMv",)),
    ("CMOVNLE", 0, {"cmovnlevalue": "alu"}, ("CMOVNLE_GPRv_GPRv",)),
    ("CMOVNLE", 0, {"cmovnlevalue": "alu", "memory_read": "load"}, ("CMOVNLE_GPRv_MEMv",)),
    ("CMOVNO", 0, {"cmovnovalue": "alu"}, ("CMOVNO_GPRv_GPRv",)),
    ("CMOVNO", 0, {"cmovnovalue": "alu", "memory_read": "load"}, ("CMOVNO_GPRv_MEMv",)),
    ("CMOVNP", 0, {"cmovnpvalue": "alu"}, ("CMOVNP_GPRv_GPRv",)),
    ("CMOVNP", 0, {"cmovnpvalue": "alu", "memory_read": "load"}, ("CMOVNP_GPRv_MEMv",)),
    ("CMOVNS", 0, {"cmovnsvalue": "alu"}, ("CMOVNS_GPRv_GPRv",)),
    ("CMOVNS", 0, {"cmovnsvalue": "alu", "memory_read": "load"}, ("CMOVNS_GPRv_MEMv",)),
    ("CMOVNZ", 0, {"cmovnzvalue": "alu"}, ("CMOVNZ_GPRv_GPRv",)),
    ("CMOVNZ", 0, {"cmovnzvalue": "alu", "memory_read": "load"}, ("CMOVNZ_GPRv_MEMv",)),
    ("CMOVO", 0, {"cmovovalue": "alu"}, ("CMOVO_GPRv_GPRv",)),
    ("CMOVO", 0, {"cmovovalue": "alu", "memory_read": "load"}, ("CMOVO_GPRv_MEMv",)),
    ("CMOVP", 0, {"cmovpvalue": "alu"}, ("CMOVP_GPRv_GPRv",)),
    ("CMOVP", 0, {"cmovpvalue": "alu", "memory_read": "load"}, ("CMOVP_GPRv_MEMv",)),
    ("CMOVS", 0, {"cmovsvalue": "alu"}, ("CMOVS_GPRv_GPRv",)),
    ("CMOVS", 0, {"cmovsvalue": "alu", "memory_read": "load"}, ("CMOVS_GPRv_MEMv",)),
    ("CMOVZ", 0, {"cmovzvalue": "alu"}, ("CMOVZ_GPRv_GPRv",)),
    ("CMOVZ", 0, {"cmovzvalue": "alu", "memory_read": "load"}, ("CMOVZ_GPRv_MEMv",)),
    ("CMP", 0, {"cmpf": "alu"}, ("CMP_GPR8_GPR8_38", "CMP_GPR8_GPR8_3A", "CMP_GPRv_GPRv_39",
        "CMP_GPRv_GPRv_3B",)),
    ("CMP", 0, {"cmpf": "alu", "memory_read": "load"}, ("CMP_GPR8_MEMb", "CMP_GPRv_MEMv",
        "CMP_MEMb_GPR8", "CMP_MEMv_GPRv",)),
    ("CMP", 0, {"cmpfi": "alu"}, ("CMP_AL_IMMb", "CMP_GPR8_IMMb_80r7", "CMP_GPRv_IMMb",
        "CMP_GPRv_IMMz",)),
    ("CMP", 0, {"cmpfi": "alu", "memory_read": "load"}, ("CMP_MEMb_IMMb_80r7", "CMP_MEMv_IMMb",
        "CMP_MEMv_IMMz",)),
    ("CMPPD", 0, {"memory_read": "load"}, ("CMPPD_XMMpd_MEMpd_IMMb",)),
    ("CMPPS", 0, {"memory_read": "load"}, ("CMPPS_XMMps_MEMps_IMMb",)),
    ("CMPSS", 0, {"mcmpf2r": "vector"}, ("CMPSS_XMMss_XMMss_IMMb",)),
    ("CMPSS", 0, {"memory_read": "load", "mcmpf2r": "vector"}, ("CMPSS_XMMss_MEMss_IMMb",)),
    ("COMISD", 0, {"mcmpf2rf": "vector"}, ("COMISD_XMMsd_XMMsd",)),
    ("COMISD", 0, {"memory_read": "load", "mcmpf2rf": "vector"}, ("COMISD_XMMsd_MEMsd",)),
    ("COMISS", 0, {"mcmpf2rf": "vector"}, ("COMISS_XMMss_XMMss",)),
    ("COMISS", 0, {"memory_read": "load", "mcmpf2rf": "vector"}, ("COMISS_XMMss_MEMss",)),
    ("CRC32", 0, {"crc32value": "alu"}, ("CRC32_GPRyy_GPR8b", "CRC32_GPRyy_GPRv",)),
    ("CRC32", 0, {"crc32value": "alu", "memory_read": "load"}, ("CRC32_GPRyy_MEMb",
        "CRC32_GPRyy_MEMv",)),
    ("CVTDQ2PD", 0, {"memory_read": "load"}, ("CVTDQ2PD_XMMpd_MEMq",)),
    ("CVTDQ2PS", 0, {"memory_read": "load"}, ("CVTDQ2PS_XMMps_MEMdq",)),
    ("CVTPD2DQ", 0, {"memory_read": "load"}, ("CVTPD2DQ_XMMdq_MEMpd",)),
    ("CVTPD2PI", 0, {"cvtf2i": "vector"}, ("CVTPD2PI_MMXq_XMMpd",)),
    ("CVTPD2PI", 0, {"cvtf2i": "vector", "memory_read": "load"}, ("CVTPD2PI_MMXq_MEMpd",)),
    ("CVTPD2PS", 0, {"memory_read": "load"}, ("CVTPD2PS_XMMps_MEMpd",)),
    ("CVTPI2PD", 0, {"memory_read": "load"}, ("CVTPI2PD_XMMpd_MEMq",)),
    ("CVTPI2PS", 0, {"cvti2f": "vector", "memory_read": "load"}, ("CVTPI2PS_XMMq_MEMq",)),
    ("CVTPS2DQ", 0, {"memory_read": "load"}, ("CVTPS2DQ_XMMdq_MEMps",)),
    ("CVTPS2PD", 0, {"memory_read": "load"}, ("CVTPS2PD_XMMpd_MEMq",)),
    ("CVTPS2PI", 0, {"cvtf2i": "vector", "memory_read": "load"}, ("CVTPS2PI_MMXq_MEMq",)),
    ("CVTSD2SI", 0, {"cvtf2i": "alu", "memory_read": "load", "mov2int": "alu"},
        ("CVTSD2SI_GPR32d_MEMsd", "CVTSD2SI_GPR64q_MEMsd",)),
    ("CVTSD2SI", 0, {"cvtf2i": "alu", "mov2int": "alu"}, ("CVTSD2SI_GPR32d_XMMsd",
        "CVTSD2SI_GPR64q_XMMsd",)),
    ("CVTSD2SS", 0, {"scalar_convert": "convert", "memory_read": "load", "scalar_merge":
        "shuffle"}, ("CVTSD2SS_XMMss_MEMsd",)),
    ("CVTSD2SS", 0, {"scalar_convert": "convert", "scalar_merge": "shuffle"},
        ("CVTSD2SS_XMMss_XMMsd",)),
    ("CVTSI2SD", 0, {"cvti2f": "vector", "memory_read": "load"}, ("CVTSI2SD_XMMsd_MEMd",
        "CVTSI2SD_XMMsd_MEMq",)),
    ("CVTSI2SS", 0, {"cvti2f": "vector", "memory_read": "load"}, ("CVTSI2SS_XMMss_MEMd",)),
    ("CVTSI2SS", 0, {"memory_read": "load"}, ("CVTSI2SS_XMMss_MEMq",)),
    ("CVTSS2SD", 0, {"cvtf2f": "vector", "memory_read": "load"}, ("CVTSS2SD_XMMsd_MEMss",)),
    ("CVTSS2SI", 0, {"cvtf2i": "alu", "memory_read": "load", "mov2int": "alu"},
        ("CVTSS2SI_GPR32d_MEMss", "CVTSS2SI_GPR64q_MEMss",)),
    ("CVTSS2SI", 0, {"cvtf2i": "alu", "mov2int": "alu"}, ("CVTSS2SI_GPR32d_XMMss",)),
    ("CVTTPD2DQ", 0, {"memory_read": "load"}, ("CVTTPD2DQ_XMMdq_MEMpd",)),
    ("CVTTPD2PI", 0, {"cvtf2i": "vector"}, ("CVTTPD2PI_MMXq_XMMpd",)),
    ("CVTTPD2PI", 0, {"cvtf2i": "vector", "memory_read": "load"}, ("CVTTPD2PI_MMXq_MEMpd",)),
    ("CVTTPS2DQ", 0, {"memory_read": "load"}, ("CVTTPS2DQ_XMMdq_MEMps",)),
    ("CVTTPS2PI", 0, {"cvtf2i": "vector", "memory_read": "load"}, ("CVTTPS2PI_MMXq_MEMq",)),
    ("CVTTSD2SI", 0, {"cvtf2i": "alu", "memory_read": "load", "mov2int": "alu"},
        ("CVTTSD2SI_GPR32d_MEMsd", "CVTTSD2SI_GPR64q_MEMsd",)),
    ("CVTTSD2SI", 0, {"cvtf2i": "alu", "mov2int": "alu"}, ("CVTTSD2SI_GPR32d_XMMsd",
        "CVTTSD2SI_GPR64q_XMMsd",)),
    ("CVTTSS2SI", 0, {"cvtf2i": "alu", "memory_read": "load", "mov2int": "alu"},
        ("CVTTSS2SI_GPR32d_MEMss", "CVTTSS2SI_GPR64q_MEMss",)),
    ("CVTTSS2SI", 0, {"cvtf2i": "alu", "mov2int": "alu"}, ("CVTTSS2SI_GPR32d_XMMss",)),
    ("DEC", 0, {"integer_sub_immediate": "alu"}, ("DEC_GPR8",)),
    ("DEC", 0, {"memory_read": "load", "memory_store_address": "store_address",
        "memory_store_data": "store_data", "subi": "alu"}, ("DEC_MEMb", "DEC_MEMv",)),
    ("DEC", 2, {"integer_sub_immediate": "alu"}, ("DEC_GPRv_FFr1",)),
    ("DEC", 4, {"integer_sub_immediate": "alu"}, ("DEC_GPRv_FFr1",)),
    ("DEC", 8, {"integer_sub_immediate": "alu"}, ("DEC_GPRv_FFr1",)),
    ("DIV", 0, {"memory_read": "load"}, ("DIV_MEMb", "DIV_MEMv",)),
    ("DIVPD", 0, {"memory_read": "load", "mxmmdivf": "fp_divider"}, ("DIVPD_XMMpd_MEMpd",)),
    ("DIVPD", 0, {"mxmmdivf": "fp_divider"}, ("DIVPD_XMMpd_XMMpd",)),
    ("DIVPS", 0, {"memory_read": "load", "mxmmdivf": "fp_divider"}, ("DIVPS_XMMps_MEMps",)),
    ("DIVPS", 0, {"mxmmdivf": "fp_divider"}, ("DIVPS_XMMps_XMMps",)),
    ("DIVSD", 0, {"memory_read": "load", "mxmmdivs": "fp_divider"}, ("DIVSD_XMMsd_MEMsd",)),
    ("DIVSD", 0, {"mxmmdivs": "fp_divider"}, ("DIVSD_XMMsd_XMMsd",)),
    ("DIVSS", 0, {"memory_read": "load", "mxmmdivs": "fp_divider"}, ("DIVSS_XMMss_MEMss",)),
    ("DIVSS", 0, {"mxmmdivs": "fp_divider"}, ("DIVSS_XMMss_XMMss",)),
    ("DPPD", 0, {"memory_read": "load"}, ("DPPD_XMMdq_MEMdq_IMMb",)),
    ("EXTRACTPS", 0, {"memory_store": "store_address"}, ("EXTRACTPS_MEMd_XMMps_IMMb",)),
    ("GF2P8AFFINEINVQB", 0, {"gf2p8affineinvqb": "vector"},
        ("GF2P8AFFINEINVQB_XMMu8_XMMu64_IMM8",)),
    ("GF2P8AFFINEINVQB", 0, {"gf2p8affineinvqb": "vector", "memory_read": "load"},
        ("GF2P8AFFINEINVQB_XMMu8_MEMu64_IMM8",)),
    ("GF2P8AFFINEQB", 0, {"gf2p8affineqb": "vector"}, ("GF2P8AFFINEQB_XMMu8_XMMu64_IMM8",)),
    ("GF2P8AFFINEQB", 0, {"gf2p8affineqb": "vector", "memory_read": "load"},
        ("GF2P8AFFINEQB_XMMu8_MEMu64_IMM8",)),
    ("GF2P8MULB", 0, {"gf2p8mulb": "vector"}, ("GF2P8MULB_XMMu8_XMMu8",)),
    ("GF2P8MULB", 0, {"gf2p8mulb": "vector", "memory_read": "load"}, ("GF2P8MULB_XMMu8_MEMu8",)),
    ("HADDPD", 0, {"memory_read": "load", "mxmmaddf": "fp_pipeline"}, ("HADDPD_XMMpd_MEMpd",)),
    ("HADDPD", 0, {"mxmmaddf": "fp_pipeline"}, ("HADDPD_XMMpd_XMMpd",)),
    ("HADDPS", 0, {"memory_read": "load", "mxmmaddf": "fp_pipeline"}, ("HADDPS_XMMps_MEMps",)),
    ("HADDPS", 0, {"mxmmaddf": "fp_pipeline"}, ("HADDPS_XMMps_XMMps",)),
    ("HSUBPD", 0, {"memory_read": "load", "mxmmsubf": "fp_pipeline"}, ("HSUBPD_XMMpd_MEMpd",)),
    ("HSUBPD", 0, {"mxmmsubf": "fp_pipeline"}, ("HSUBPD_XMMpd_XMMpd",)),
    ("HSUBPS", 0, {"memory_read": "load", "mxmmsubf": "fp_pipeline"}, ("HSUBPS_XMMps_MEMps",)),
    ("HSUBPS", 0, {"mxmmsubf": "fp_pipeline"}, ("HSUBPS_XMMps_XMMps",)),
    ("IDIV", 0, {"memory_read": "load"}, ("IDIV_MEMb", "IDIV_MEMv",)),
    ("IMUL", 0, {"memory_read": "load"}, ("IMUL_MEMb", "IMUL_MEMv", "IMUL_GPRv_MEMv",
        "IMUL_GPRv_MEMv_IMMz", "IMUL_GPRv_MEMv_IMMb",)),
    ("INC", 0, {"integer_add_immediate": "alu"}, ("INC_GPR8",)),
    ("INC", 0, {"integer_add_immediate": "alu", "memory_read": "load", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("INC_MEMb", "INC_MEMv",)),
    ("INC", 2, {"integer_add_immediate": "alu"}, ("INC_GPRv_FFr0",)),
    ("INC", 4, {"integer_add_immediate": "alu"}, ("INC_GPRv_FFr0",)),
    ("INC", 8, {"integer_add_immediate": "alu"}, ("INC_GPRv_FFr0",)),
    ("INC_LOCK", 0, {"integer_add_immediate": "alu", "memory_read": "load", "memory_store":
        "store_address"}, ("INC_LOCK_MEMb", "INC_LOCK_MEMv",)),
    ("LDDQU", 0, {"memory_read": "load"}, ("LDDQU_XMMpd_MEMdq",)),
    ("LFENCE", 0, {"fence_enter": "alu", "lfence": "alu"}, ("LFENCE",)),
    ("LZCNT", 0, {"lzcntvalue": "alu"}, ("LZCNT_GPRv_GPRv",)),
    ("LZCNT", 0, {"memory_read": "load", "lzcntvalue": "alu"}, ("LZCNT_GPRv_MEMv",)),
    ("MAXPD", 0, {"memory_read": "load"}, ("MAXPD_XMMpd_MEMpd",)),
    ("MAXPS", 0, {"memory_read": "load"}, ("MAXPS_XMMps_MEMps",)),
    ("MAXSD", 0, {"memory_read": "load", "mmaxf": "vector"}, ("MAXSD_XMMsd_MEMsd",)),
    ("MAXSD", 0, {"mmaxf": "vector"}, ("MAXSD_XMMsd_XMMsd",)),
    ("MAXSS", 0, {"memory_read": "load", "mmaxf": "vector"}, ("MAXSS_XMMss_MEMss",)),
    ("MAXSS", 0, {"mmaxf": "vector"}, ("MAXSS_XMMss_XMMss",)),
    ("MINPD", 0, {"memory_read": "load"}, ("MINPD_XMMpd_MEMpd",)),
    ("MINPS", 0, {"memory_read": "load"}, ("MINPS_XMMps_MEMps",)),
    ("MINSD", 0, {"memory_read": "load", "mminf": "vector"}, ("MINSD_XMMsd_MEMsd",)),
    ("MINSD", 0, {"mminf": "vector"}, ("MINSD_XMMsd_XMMsd",)),
    ("MINSS", 0, {"memory_read": "load", "mminf": "vector"}, ("MINSS_XMMss_MEMss",)),
    ("MINSS", 0, {"mminf": "vector"}, ("MINSS_XMMss_XMMss",)),
    ("MOV", 0, {"memory_read": "load"}, ("MOV_GPR8_MEMb", "MOV_GPRv_MEMv",)),
    ("MOV", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOV_MEMb_GPR8", "MOV_MEMv_GPRv",)),
    ("MOV", 0, {"mov": "alu"}, ("MOV_GPR8_GPR8_88", "MOV_GPR8_GPR8_8A", "MOV_GPRv_GPRv_89",
        "MOV_GPRv_GPRv_8B",)),
    ("MOVAPD", 0, {"memory_read": "load"}, ("MOVAPD_XMMpd_MEMpd",)),
    ("MOVAPD", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVAPD_MEMpd_XMMpd",)),
    ("MOVAPS", 0, {"memory_read": "load"}, ("MOVAPS_XMMps_MEMps",)),
    ("MOVAPS", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVAPS_MEMps_XMMps",)),
    ("MOVBE", 0, {"memory_read": "load", "movbevalue": "alu"}, ("MOVBE_GPRv_MEMv",)),
    ("MOVBE", 0, {"memory_store": "store_address"}, ("MOVBE_MEMv_GPRv",)),
    ("MOVD", 0, {"memory_read": "load"}, ("MOVD_MMXq_MEMd", "MOVD_XMMdq_MEMd",)),
    ("MOVD", 0, {"memory_store": "store_address"}, ("MOVD_MEMd_MMXd", "MOVD_MEMd_XMMd",)),
    ("MOVD", 0, {"mov2fp": "vector"}, ("MOVD_MMXq_GPR32",)),
    ("MOVD", 0, {"mov2int": "vector"}, ("MOVD_GPR32_MMXd",)),
    ("MOVD", 0, {"mxmmfromint": "vector"}, ("MOVD_XMMdq_GPR32",)),
    ("MOVD", 0, {"mxmmtoint": "vector"}, ("MOVD_GPR32_XMMd",)),
    ("MOVDQA", 0, {"memory_read": "load"}, ("MOVDQA_XMMdq_MEMdq",)),
    ("MOVDQA", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVDQA_MEMdq_XMMdq",)),
    ("MOVDQU", 0, {"memory_read": "load"}, ("MOVDQU_XMMdq_MEMdq",)),
    ("MOVDQU", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVDQU_MEMdq_XMMdq",)),
    ("MOVHPD", 0, {"memory_read": "load", "mxmmmergehi": "vector"}, ("MOVHPD_XMMsd_MEMq",)),
    ("MOVHPD", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVHPD_MEMq_XMMsd",)),
    ("MOVHPS", 0, {"memory_read": "load", "mxmmmergehi": "vector"}, ("MOVHPS_XMMq_MEMq",)),
    ("MOVHPS", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVHPS_MEMq_XMMps",)),
    ("MOVLPD", 0, {"memory_read": "load", "mxmmmergelo": "vector"}, ("MOVLPD_XMMsd_MEMq",)),
    ("MOVLPD", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVLPD_MEMq_XMMsd",)),
    ("MOVLPS", 0, {"memory_read": "load", "mxmmmergelo": "vector"}, ("MOVLPS_XMMq_MEMq",)),
    ("MOVLPS", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVLPS_MEMq_XMMq",)),
    ("MOVMSKPD", 0, {"mxmmsign": "vector"}, ("MOVMSKPD_GPR32_XMMpd",)),
    ("MOVMSKPS", 0, {"mxmmsign": "vector"}, ("MOVMSKPS_GPR32_XMMps",)),
    ("MOVNTDQ", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVNTDQ_MEMdq_XMMdq",)),
    ("MOVNTPD", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVNTPD_MEMdq_XMMpd",)),
    ("MOVNTPS", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVNTPS_MEMdq_XMMps",)),
    ("MOVNTQ", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVNTQ_MEMq_MMXq",)),
    ("MOVQ", 0, {"memory_read": "load"}, ("MOVQ_MMXq_MEMq_0F6E", "MOVQ_MMXq_MEMq_0F6F",
        "MOVQ_XMMdq_MEMq_0F7E", "MOVQ_XMMdq_MEMq_0F6E",)),
    ("MOVQ", 0, {"memory_store": "store_address"}, ("MOVQ_MEMq_MMXq_0F7E", "MOVQ_MEMq_MMXq_0F7F",
        "MOVQ_MEMq_XMMq_0F7E", "MOVQ_MEMq_XMMq_0FD6",)),
    ("MOVQ", 0, {"mxmmmovq": "vector"}, ("MOVQ_XMMdq_XMMq_0F7E", "MOVQ_XMMdq_XMMq_0FD6",)),
    ("MOVSHDUP", 0, {"memory_read": "load"}, ("MOVSHDUP_XMMps_MEMps",)),
    ("MOVSLDUP", 0, {"memory_read": "load"}, ("MOVSLDUP_XMMps_MEMps",)),
    ("MOVSS", 0, {"memory_read": "load"}, ("MOVSS_XMMdq_MEMss",)),
    ("MOVSS", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVSS_MEMss_XMMss",)),
    ("MOVSX", 0, {"memory_read": "load"}, ("MOVSX_GPR32_MEMw", "MOVSX_GPR64_MEMw",)),
    ("MOVSX", 0, {"memory_read": "load", "sexti": "alu"}, ("MOVSX_GPR16_MEMw",)),
    ("MOVSX", 0, {"sextbyte": "alu"}, ("MOVSX_GPRv_GPR8",)),
    ("MOVSX", 2, {"memory_read": "load"}, ("MOVSX_GPRv_MEMb",)),
    ("MOVSX", 4, {"memory_read": "load"}, ("MOVSX_GPRv_MEMb",)),
    ("MOVSX", 8, {"memory_read": "load"}, ("MOVSX_GPRv_MEMb",)),
    ("MOVSXD", 0, {"memory_read": "load"}, ("MOVSXD_GPR64_MEMd",)),
    ("MOVSXD", 2, {"memory_read": "load"}, ("MOVSXD_GPRz_MEMz",)),
    ("MOVSXD", 4, {"memory_read": "load"}, ("MOVSXD_GPRz_MEMz",)),
    ("MOVUPD", 0, {"memory_read": "load"}, ("MOVUPD_XMMpd_MEMpd",)),
    ("MOVUPD", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVUPD_MEMpd_XMMpd",)),
    ("MOVUPS", 0, {"memory_read": "load"}, ("MOVUPS_XMMps_MEMps",)),
    ("MOVUPS", 0, {"memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("MOVUPS_MEMps_XMMps",)),
    ("MOVZX", 0, {"memory_read": "load"}, ("MOVZX_GPR64_MEMw", "MOVZX_GPR32_MEMw",)),
    ("MOVZX", 0, {"memory_read": "load", "zexti": "alu"}, ("MOVZX_GPR16_MEMw",)),
    ("MOVZX", 0, {"zextbyte": "alu"}, ("MOVZX_GPRv_GPR8",)),
    ("MOVZX", 0, {"zexti": "alu"}, ("MOVZX_GPRv_GPR16",)),
    ("MOVZX", 2, {"memory_read": "load"}, ("MOVZX_GPRv_MEMb",)),
    ("MOVZX", 4, {"memory_read": "load"}, ("MOVZX_GPRv_MEMb",)),
    ("MOVZX", 8, {"memory_read": "load"}, ("MOVZX_GPRv_MEMb",)),
    ("MPSADBW", 0, {"memory_read": "load"}, ("MPSADBW_XMMdq_MEMdq_IMMb",)),
    ("MUL", 0, {"memory_read": "load"}, ("MUL_MEMb", "MUL_MEMv",)),
    ("MULPD", 0, {"memory_read": "load", "mxmmmulf": "fp_pipeline"}, ("MULPD_XMMpd_MEMpd",)),
    ("MULPD", 0, {"mxmmmulf": "fp_pipeline"}, ("MULPD_XMMpd_XMMpd",)),
    ("MULPS", 0, {"memory_read": "load", "mxmmmulf": "fp_pipeline"}, ("MULPS_XMMps_MEMps",)),
    ("MULPS", 0, {"mxmmmulf": "fp_pipeline"}, ("MULPS_XMMps_XMMps",)),
    ("MULSD", 0, {"memory_read": "load", "mxmmmuls": "fp_pipeline"}, ("MULSD_XMMsd_MEMsd",)),
    ("MULSD", 0, {"mxmmmuls": "fp_pipeline"}, ("MULSD_XMMsd_XMMsd",)),
    ("MULSS", 0, {"memory_read": "load", "mxmmmuls": "fp_pipeline"}, ("MULSS_XMMss_MEMss",)),
    ("MULSS", 0, {"mxmmmuls": "fp_pipeline"}, ("MULSS_XMMss_XMMss",)),
    ("MULX", 0, {"memory_read": "load", "product_high": "alu", "unsigned_product": "multiply"},
        ("MULX_GPR32d_GPR32d_MEMd",)),
    ("MULX", 0, {"memory_read": "load", "product_high": "shuffle", "unsigned_product":
        "multiply"}, ("MULX_GPR64q_GPR64q_MEMq",)),
    ("MULX", 0, {"unsigned_product": "multiply", "product_high": "alu"},
        ("MULX_GPR32d_GPR32d_GPR32d",)),
    ("MULX", 0, {"unsigned_product": "multiply", "product_high": "shuffle"},
        ("MULX_GPR64q_GPR64q_GPR64q",)),
    ("NEG", 0, {"integer_sub": "alu"}, ("NEG_GPR8", "NEG_GPRv",)),
    ("NEG", 0, {"memory_read": "load", "memory_store_address": "store_address",
        "memory_store_data": "store_data", "sub": "alu"}, ("NEG_MEMb", "NEG_MEMv",)),
    ("NOT", 0, {"memory_read": "load", "notvalue": "alu", "memory_store_address": "store_address",
        "memory_store_data": "store_data"}, ("NOT_MEMb", "NOT_MEMv",)),
    ("NOT", 0, {"notvalue": "alu"}, ("NOT_GPR8", "NOT_GPRv",)),
    ("OR", 0, {"integer_or": "alu"}, ("OR_GPR8_GPR8_08", "OR_GPR8_GPR8_0A", "OR_GPRv_GPRv_09",
        "OR_GPRv_GPRv_0B",)),
    ("OR", 0, {"integer_or_immediate": "alu"}, ("OR_AL_IMMb", "OR_GPR8_IMMb_80r1", "OR_GPRv_IMMb",
        "OR_GPRv_IMMz",)),
    ("OR", 0, {"memory_read": "load", "integer_or": "alu"}, ("OR_GPR8_MEMb", "OR_GPRv_MEMv",)),
    ("OR", 0, {"memory_read": "load", "integer_or": "alu", "integer_or_immediate": "alu",
        "memory_store": "store_address"}, ("OR_MEMb_IMMb_80r1", "OR_MEMv_IMMb", "OR_MEMv_IMMz",)),
    ("OR", 0, {"memory_read": "load", "integer_or": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("OR_MEMb_GPR8", "OR_MEMv_GPRv",)),
    ("ORPD", 0, {"memory_read": "load", "packed_or": "vector"}, ("ORPD_XMMxuq_MEMxuq",)),
    ("ORPD", 0, {"packed_or": "vector"}, ("ORPD_XMMxuq_XMMxuq",)),
    ("ORPS", 0, {"memory_read": "load", "packed_or": "vector"}, ("ORPS_XMMxud_MEMxud",)),
    ("ORPS", 0, {"packed_or": "vector"}, ("ORPS_XMMxud_XMMxud",)),
    ("PABSB", 0, {"memory_read": "load"}, ("PABSB_XMMdq_MEMdq",)),
    ("PABSB", 0, {"memory_read": "load", "pabs": "vector"}, ("PABSB_MMXq_MEMq",)),
    ("PABSB", 0, {"pabs": "vector"}, ("PABSB_MMXq_MMXq",)),
    ("PABSD", 0, {"memory_read": "load"}, ("PABSD_XMMdq_MEMdq",)),
    ("PABSD", 0, {"memory_read": "load", "pabs": "vector"}, ("PABSD_MMXq_MEMq",)),
    ("PABSD", 0, {"pabs": "vector"}, ("PABSD_MMXq_MMXq",)),
    ("PABSW", 0, {"memory_read": "load"}, ("PABSW_XMMdq_MEMdq",)),
    ("PABSW", 0, {"memory_read": "load", "pabs": "vector"}, ("PABSW_MMXq_MEMq",)),
    ("PABSW", 0, {"pabs": "vector"}, ("PABSW_MMXq_MMXq",)),
    ("PACKSSDW", 0, {"memory_read": "load"}, ("PACKSSDW_MMXq_MEMq",)),
    ("PACKSSDW", 0, {"memory_read": "load", "mxmmpack": "shuffle"}, ("PACKSSDW_XMMdq_MEMdq",)),
    ("PACKSSDW", 0, {"mxmmpack": "shuffle"}, ("PACKSSDW_XMMdq_XMMdq",)),
    ("PACKSSWB", 0, {"memory_read": "load"}, ("PACKSSWB_MMXq_MEMq",)),
    ("PACKSSWB", 0, {"memory_read": "load", "mxmmpack": "shuffle"}, ("PACKSSWB_XMMdq_MEMdq",)),
    ("PACKSSWB", 0, {"mxmmpack": "shuffle"}, ("PACKSSWB_XMMdq_XMMdq",)),
    ("PACKUSDW", 0, {"memory_read": "load", "mxmmpack": "shuffle"}, ("PACKUSDW_XMMdq_MEMdq",)),
    ("PACKUSDW", 0, {"mxmmpack": "shuffle"}, ("PACKUSDW_XMMdq_XMMdq",)),
    ("PACKUSWB", 0, {"memory_read": "load"}, ("PACKUSWB_MMXq_MEMq",)),
    ("PACKUSWB", 0, {"memory_read": "load", "mxmmpack": "shuffle"}, ("PACKUSWB_XMMdq_MEMdq",)),
    ("PACKUSWB", 0, {"mxmmpack": "shuffle"}, ("PACKUSWB_XMMdq_XMMdq",)),
    ("PADDB", 0, {"memory_read": "load", "packed_add": "vector"}, ("PADDB_MMXq_MEMq",)),
    ("PADDB", 0, {"memory_read": "load", "packed_add": "vector_add"}, ("PADDB_XMMdq_MEMdq",)),
    ("PADDB", 0, {"packed_add": "vector"}, ("PADDB_MMXq_MMXq",)),
    ("PADDB", 0, {"packed_add": "vector_add"}, ("PADDB_XMMdq_XMMdq",)),
    ("PADDD", 0, {"memory_read": "load", "packed_add": "vector"}, ("PADDD_MMXq_MEMq",)),
    ("PADDD", 0, {"memory_read": "load", "packed_add": "vector_add"}, ("PADDD_XMMdq_MEMdq",)),
    ("PADDD", 0, {"packed_add": "vector"}, ("PADDD_MMXq_MMXq",)),
    ("PADDD", 0, {"packed_add": "vector_add"}, ("PADDD_XMMdq_XMMdq",)),
    ("PADDQ", 0, {"memory_read": "load", "packed_add": "vector"}, ("PADDQ_MMXq_MEMq",)),
    ("PADDQ", 0, {"memory_read": "load", "packed_add": "vector_add"}, ("PADDQ_XMMdq_MEMdq",)),
    ("PADDQ", 0, {"packed_add": "vector"}, ("PADDQ_MMXq_MMXq",)),
    ("PADDQ", 0, {"packed_add": "vector_add"}, ("PADDQ_XMMdq_XMMdq",)),
    ("PADDSB", 0, {"memory_read": "load", "packed_add": "vector"}, ("PADDSB_MMXq_MEMq",
        "PADDSB_XMMdq_MEMdq",)),
    ("PADDSB", 0, {"packed_add": "vector"}, ("PADDSB_MMXq_MMXq", "PADDSB_XMMdq_XMMdq",)),
    ("PADDSW", 0, {"memory_read": "load", "packed_add": "vector"}, ("PADDSW_MMXq_MEMq",
        "PADDSW_XMMdq_MEMdq",)),
    ("PADDSW", 0, {"packed_add": "vector"}, ("PADDSW_MMXq_MMXq", "PADDSW_XMMdq_XMMdq",)),
    ("PADDUSB", 0, {"memory_read": "load", "packed_add": "vector"}, ("PADDUSB_MMXq_MEMq",
        "PADDUSB_XMMdq_MEMdq",)),
    ("PADDUSB", 0, {"packed_add": "vector"}, ("PADDUSB_MMXq_MMXq", "PADDUSB_XMMdq_XMMdq",)),
    ("PADDUSW", 0, {"memory_read": "load", "packed_add": "vector"}, ("PADDUSW_MMXq_MEMq",
        "PADDUSW_XMMdq_MEMdq",)),
    ("PADDUSW", 0, {"packed_add": "vector"}, ("PADDUSW_MMXq_MMXq", "PADDUSW_XMMdq_XMMdq",)),
    ("PADDW", 0, {"memory_read": "load", "packed_add": "vector"}, ("PADDW_MMXq_MEMq",)),
    ("PADDW", 0, {"memory_read": "load", "packed_add": "vector_add"}, ("PADDW_XMMdq_MEMdq",)),
    ("PADDW", 0, {"packed_add": "vector"}, ("PADDW_MMXq_MMXq",)),
    ("PADDW", 0, {"packed_add": "vector_add"}, ("PADDW_XMMdq_XMMdq",)),
    ("PALIGNR", 0, {"memory_read": "load", "mpalignr": "vector"}, ("PALIGNR_MMXq_MEMq_IMMb",)),
    ("PALIGNR", 0, {"memory_read": "load", "mxmmpalignr": "shuffle"},
        ("PALIGNR_XMMdq_MEMdq_IMMb",)),
    ("PALIGNR", 0, {"mpalignr": "vector"}, ("PALIGNR_MMXq_MMXq_IMMb",)),
    ("PALIGNR", 0, {"mxmmpalignr": "shuffle"}, ("PALIGNR_XMMdq_XMMdq_IMMb",)),
    ("PAND", 0, {"memory_read": "load", "packed_and": "vector"}, ("PAND_XMMdq_MEMdq",
        "PAND_MMXq_MEMq",)),
    ("PAND", 0, {"packed_and": "vector"}, ("PAND_XMMdq_XMMdq", "PAND_MMXq_MMXq",)),
    ("PANDN", 0, {"memory_read": "load", "packed_andnot": "vector"}, ("PANDN_XMMdq_MEMdq",
        "PANDN_MMXq_MEMq",)),
    ("PANDN", 0, {"packed_andnot": "vector"}, ("PANDN_XMMdq_XMMdq", "PANDN_MMXq_MMXq",)),
    ("PAUSE", 0, {"pause_enter": "alu", "pause_exit": "alu"}, ("PAUSE",)),
    ("PAVGB", 0, {"memory_read": "load", "packed_average": "vector"}, ("PAVGB_MMXq_MEMq",
        "PAVGB_XMMdq_MEMdq",)),
    ("PAVGB", 0, {"packed_average": "vector"}, ("PAVGB_MMXq_MMXq", "PAVGB_XMMdq_XMMdq",)),
    ("PAVGW", 0, {"memory_read": "load", "packed_average": "vector"}, ("PAVGW_MMXq_MEMq",
        "PAVGW_XMMdq_MEMdq",)),
    ("PAVGW", 0, {"packed_average": "vector"}, ("PAVGW_MMXq_MMXq", "PAVGW_XMMdq_XMMdq",)),
    ("PBLENDVB", 0, {"memory_read": "load"}, ("PBLENDVB_XMMdq_MEMdq",)),
    ("PBLENDW", 0, {"memory_read": "load"}, ("PBLENDW_XMMdq_MEMdq_IMMb",)),
    ("PCLMULQDQ", 0, {"memory_read": "load", "pclmulqdq": "vector"},
        ("PCLMULQDQ_XMMdq_MEMdq_IMMb",)),
    ("PCLMULQDQ", 0, {"pclmulqdq": "vector"}, ("PCLMULQDQ_XMMdq_XMMdq_IMMb",)),
    ("PCMPEQB", 0, {"memory_read": "load", "packed_compare": "vector"}, ("PCMPEQB_MMXq_MEMq",
        "PCMPEQB_XMMdq_MEMdq",)),
    ("PCMPEQB", 0, {"packed_compare": "vector"}, ("PCMPEQB_MMXq_MMXq", "PCMPEQB_XMMdq_XMMdq",)),
    ("PCMPEQD", 0, {"memory_read": "load", "packed_compare": "vector"}, ("PCMPEQD_MMXq_MEMq",
        "PCMPEQD_XMMdq_MEMdq",)),
    ("PCMPEQD", 0, {"packed_compare": "vector"}, ("PCMPEQD_MMXq_MMXq", "PCMPEQD_XMMdq_XMMdq",)),
    ("PCMPEQQ", 0, {"memory_read": "load", "packed_compare": "vector"}, ("PCMPEQQ_XMMdq_MEMdq",)),
    ("PCMPEQQ", 0, {"packed_compare": "vector"}, ("PCMPEQQ_XMMdq_XMMdq",)),
    ("PCMPEQW", 0, {"memory_read": "load", "packed_compare": "vector"}, ("PCMPEQW_MMXq_MEMq",
        "PCMPEQW_XMMdq_MEMdq",)),
    ("PCMPEQW", 0, {"packed_compare": "vector"}, ("PCMPEQW_MMXq_MMXq", "PCMPEQW_XMMdq_XMMdq",)),
    ("PCMPGTB", 0, {"memory_read": "load", "packed_compare": "vector"}, ("PCMPGTB_MMXq_MEMq",
        "PCMPGTB_XMMdq_MEMdq",)),
    ("PCMPGTB", 0, {"packed_compare": "vector"}, ("PCMPGTB_MMXq_MMXq", "PCMPGTB_XMMdq_XMMdq",)),
    ("PCMPGTD", 0, {"memory_read": "load", "packed_compare": "vector"}, ("PCMPGTD_MMXq_MEMq",
        "PCMPGTD_XMMdq_MEMdq",)),
    ("PCMPGTD", 0, {"packed_compare": "vector"}, ("PCMPGTD_MMXq_MMXq", "PCMPGTD_XMMdq_XMMdq",)),
    ("PCMPGTQ", 0, {"memory_read": "load", "packed_compare": "vector"}, ("PCMPGTQ_XMMdq_MEMdq",)),
    ("PCMPGTQ", 0, {"packed_compare": "vector"}, ("PCMPGTQ_XMMdq_XMMdq",)),
    ("PCMPGTW", 0, {"memory_read": "load", "packed_compare": "vector"}, ("PCMPGTW_MMXq_MEMq",
        "PCMPGTW_XMMdq_MEMdq",)),
    ("PCMPGTW", 0, {"packed_compare": "vector"}, ("PCMPGTW_MMXq_MMXq", "PCMPGTW_XMMdq_XMMdq",)),
    ("PCMPISTRI", 0, {"memory_read": "load"}, ("PCMPISTRI_XMMdq_MEMdq_IMMb",)),
    ("PCMPISTRM", 0, {"memory_read": "load"}, ("PCMPISTRM_XMMdq_MEMdq_IMMb",)),
    ("PDEP", 0, {"memory_read": "load", "pdepvalue": "alu"}, ("PDEP_GPR32d_GPR32d_MEMd",
        "PDEP_GPR64q_GPR64q_MEMq",)),
    ("PDEP", 0, {"pdepvalue": "alu"}, ("PDEP_GPR32d_GPR32d_GPR32d",
        "PDEP_GPR64q_GPR64q_GPR64q",)),
    ("PEXT", 0, {"memory_read": "load", "pextvalue": "alu"}, ("PEXT_GPR32d_GPR32d_MEMd",
        "PEXT_GPR64q_GPR64q_MEMq",)),
    ("PEXT", 0, {"pextvalue": "alu"}, ("PEXT_GPR32d_GPR32d_GPR32d",
        "PEXT_GPR64q_GPR64q_GPR64q",)),
    ("PEXTRB", 0, {"memory_store": "store_address"}, ("PEXTRB_MEMb_XMMdq_IMMb",)),
    ("PEXTRB", 0, {"mov2int": "vector"}, ("PEXTRB_GPR32d_XMMdq_IMMb",)),
    ("PEXTRD", 0, {"memory_store": "store_address"}, ("PEXTRD_MEMd_XMMdq_IMMb",)),
    ("PEXTRD", 0, {"mov2int": "vector"}, ("PEXTRD_GPR32d_XMMdq_IMMb",)),
    ("PEXTRQ", 0, {"memory_store": "store_address"}, ("PEXTRQ_MEMq_XMMdq_IMMb",)),
    ("PEXTRQ", 0, {"mov2int": "vector"}, ("PEXTRQ_GPR64q_XMMdq_IMMb",)),
    ("PEXTRW", 0, {"mov2int": "vector"}, ("PEXTRW_GPR32_XMMdq_IMMb",)),
    *(
        (name, 0, {**read, "phaddeven": "shuffle", "phaddodd": "shuffle",
                   "phaddsum": "vector_add"}, (f"{name}_XMMdq_{source}",))
        for name in ("PHADDD", "PHADDSW", "PHADDW", "PHSUBD", "PHSUBSW", "PHSUBW")
        for source, read in (("XMMdq", {}), ("MEMdq", {"memory_read": "load"}))
    ),
    ("PHADDD", 0, {"memory_read": "load"}, ("PHADDD_MMXq_MEMq",)),
    ("PHADDSW", 0, {"memory_read": "load"}, ("PHADDSW_MMXq_MEMq",)),
    ("PHADDW", 0, {"memory_read": "load", "mmphaddeven": "shuffle", "mmphaddodd": "shuffle",
        "mmphaddsum": "mmx_state"}, ("PHADDW_MMXq_MEMq",)),
    ("PHADDW", 0, {"mmphaddeven": "shuffle", "mmphaddodd": "shuffle", "mmphaddsum": "mmx_state"},
        ("PHADDW_MMXq_MMXq",)),
    ("PHSUBD", 0, {"memory_read": "load"}, ("PHSUBD_MMXq_MEMq",)),
    ("PHSUBSW", 0, {"memory_read": "load"}, ("PHSUBSW_MMXq_MEMq",)),
    ("PHSUBW", 0, {"memory_read": "load"}, ("PHSUBW_MMXq_MEMq",)),
    ("PINSRB", 0, {"memory_read": "load"}, ("PINSRB_XMMdq_MEMb_IMMb",)),
    ("PINSRD", 0, {"memory_read": "load"}, ("PINSRD_XMMdq_MEMd_IMMb",)),
    ("PINSRQ", 0, {"memory_read": "load"}, ("PINSRQ_XMMdq_MEMq_IMMb",)),
    ("PINSRW", 0, {"memory_read": "load"}, ("PINSRW_XMMdq_MEMw_IMMb",)),
    ("PINSRW", 0, {"memory_read": "load", "mov2fp": "vector"}, ("PINSRW_MMXq_MEMw_IMMb",)),
    ("PMADDUBSW", 0, {"memory_read": "load", "packed_multiply_add": "vector"},
        ("PMADDUBSW_MMXq_MEMq", "PMADDUBSW_XMMdq_MEMdq",)),
    ("PMADDUBSW", 0, {"packed_multiply_add": "vector"}, ("PMADDUBSW_MMXq_MMXq",
        "PMADDUBSW_XMMdq_XMMdq",)),
    ("PMADDWD", 0, {"memory_read": "load"}, ("PMADDWD_MMXq_MEMq",)),
    ("PMADDWD", 0, {"memory_read": "load", "mxmmpmaddwd": "vector"}, ("PMADDWD_XMMdq_MEMdq",)),
    ("PMADDWD", 0, {"mxmmpmaddwd": "vector"}, ("PMADDWD_XMMdq_XMMdq",)),
    ("PMAXSB", 0, {"memory_read": "load", "packed_max": "vector"}, ("PMAXSB_XMMdq_MEMdq",)),
    ("PMAXSB", 0, {"packed_max": "vector"}, ("PMAXSB_XMMdq_XMMdq",)),
    ("PMAXSD", 0, {"memory_read": "load", "packed_max": "vector"}, ("PMAXSD_XMMdq_MEMdq",)),
    ("PMAXSD", 0, {"packed_max": "vector"}, ("PMAXSD_XMMdq_XMMdq",)),
    ("PMAXSW", 0, {"memory_read": "load", "packed_max": "vector"}, ("PMAXSW_XMMdq_MEMdq",
        "PMAXSW_MMXq_MEMq",)),
    ("PMAXSW", 0, {"packed_max": "vector"}, ("PMAXSW_XMMdq_XMMdq", "PMAXSW_MMXq_MMXq",)),
    ("PMAXUB", 0, {"memory_read": "load", "packed_max": "vector"}, ("PMAXUB_XMMdq_MEMdq",
        "PMAXUB_MMXq_MEMq",)),
    ("PMAXUB", 0, {"packed_max": "vector"}, ("PMAXUB_XMMdq_XMMdq", "PMAXUB_MMXq_MMXq",)),
    ("PMAXUD", 0, {"memory_read": "load", "packed_max": "vector"}, ("PMAXUD_XMMdq_MEMdq",)),
    ("PMAXUD", 0, {"packed_max": "vector"}, ("PMAXUD_XMMdq_XMMdq",)),
    ("PMAXUW", 0, {"memory_read": "load", "packed_max": "vector"}, ("PMAXUW_XMMdq_MEMdq",)),
    ("PMAXUW", 0, {"packed_max": "vector"}, ("PMAXUW_XMMdq_XMMdq",)),
    ("PMINSB", 0, {"memory_read": "load", "packed_min": "vector"}, ("PMINSB_XMMdq_MEMdq",)),
    ("PMINSB", 0, {"packed_min": "vector"}, ("PMINSB_XMMdq_XMMdq",)),
    ("PMINSD", 0, {"memory_read": "load", "packed_min": "vector"}, ("PMINSD_XMMdq_MEMdq",)),
    ("PMINSD", 0, {"packed_min": "vector"}, ("PMINSD_XMMdq_XMMdq",)),
    ("PMINSW", 0, {"memory_read": "load", "packed_min": "vector"}, ("PMINSW_XMMdq_MEMdq",
        "PMINSW_MMXq_MEMq",)),
    ("PMINSW", 0, {"packed_min": "vector"}, ("PMINSW_XMMdq_XMMdq", "PMINSW_MMXq_MMXq",)),
    ("PMINUB", 0, {"memory_read": "load", "packed_min": "vector"}, ("PMINUB_XMMdq_MEMdq",
        "PMINUB_MMXq_MEMq",)),
    ("PMINUB", 0, {"packed_min": "vector"}, ("PMINUB_XMMdq_XMMdq", "PMINUB_MMXq_MMXq",)),
    ("PMINUD", 0, {"memory_read": "load", "packed_min": "vector"}, ("PMINUD_XMMdq_MEMdq",)),
    ("PMINUD", 0, {"packed_min": "vector"}, ("PMINUD_XMMdq_XMMdq",)),
    ("PMINUW", 0, {"memory_read": "load", "packed_min": "vector"}, ("PMINUW_XMMdq_MEMdq",)),
    ("PMINUW", 0, {"packed_min": "vector"}, ("PMINUW_XMMdq_XMMdq",)),
    ("PMOVMSKB", 0, {"mxmmsign": "vector"}, ("PMOVMSKB_GPR32_XMMdq",)),
    ("PMOVSXBD", 0, {"memory_read": "load"}, ("PMOVSXBD_XMMdq_MEMd",)),
    ("PMOVSXBQ", 0, {"memory_read": "load"}, ("PMOVSXBQ_XMMdq_MEMw",)),
    ("PMOVSXBW", 0, {"memory_read": "load"}, ("PMOVSXBW_XMMdq_MEMq",)),
    ("PMOVSXDQ", 0, {"memory_read": "load"}, ("PMOVSXDQ_XMMdq_MEMq",)),
    ("PMOVSXWD", 0, {"memory_read": "load"}, ("PMOVSXWD_XMMdq_MEMq",)),
    ("PMOVSXWQ", 0, {"memory_read": "load"}, ("PMOVSXWQ_XMMdq_MEMd",)),
    ("PMOVZXBD", 0, {"memory_read": "load"}, ("PMOVZXBD_XMMdq_MEMd",)),
    ("PMOVZXBQ", 0, {"memory_read": "load"}, ("PMOVZXBQ_XMMdq_MEMw",)),
    ("PMOVZXBW", 0, {"memory_read": "load"}, ("PMOVZXBW_XMMdq_MEMq",)),
    ("PMOVZXDQ", 0, {"memory_read": "load"}, ("PMOVZXDQ_XMMdq_MEMq",)),
    ("PMOVZXWD", 0, {"memory_read": "load"}, ("PMOVZXWD_XMMdq_MEMq",)),
    ("PMOVZXWQ", 0, {"memory_read": "load"}, ("PMOVZXWQ_XMMdq_MEMd",)),
    ("PMULDQ", 0, {"memory_read": "load"}, ("PMULDQ_XMMdq_MEMdq",)),
    ("PMULHRSW", 0, {"memory_read": "load", "packed_multiply_round": "vector"},
        ("PMULHRSW_MMXq_MEMq", "PMULHRSW_XMMdq_MEMdq",)),
    ("PMULHRSW", 0, {"packed_multiply_round": "vector"}, ("PMULHRSW_MMXq_MMXq",
        "PMULHRSW_XMMdq_XMMdq",)),
    ("PMULHUW", 0, {"memory_read": "load", "packed_multiply": "vector"}, ("PMULHUW_MMXq_MEMq",
        "PMULHUW_XMMdq_MEMdq",)),
    ("PMULHUW", 0, {"packed_multiply": "vector"}, ("PMULHUW_MMXq_MMXq", "PMULHUW_XMMdq_XMMdq",)),
    ("PMULHW", 0, {"memory_read": "load", "packed_multiply": "vector"}, ("PMULHW_MMXq_MEMq",
        "PMULHW_XMMdq_MEMdq",)),
    ("PMULHW", 0, {"packed_multiply": "vector"}, ("PMULHW_MMXq_MMXq", "PMULHW_XMMdq_XMMdq",)),
    ("PMULLD", 0, {"memory_read": "load", "mmulld": "vector"}, ("PMULLD_XMMdq_MEMdq",)),
    ("PMULLD", 0, {"mmulld": "vector"}, ("PMULLD_XMMdq_XMMdq",)),
    ("PMULLW", 0, {"memory_read": "load", "packed_multiply": "vector"}, ("PMULLW_MMXq_MEMq",
        "PMULLW_XMMdq_MEMdq",)),
    ("PMULLW", 0, {"packed_multiply": "vector"}, ("PMULLW_MMXq_MMXq", "PMULLW_XMMdq_XMMdq",)),
    ("PMULUDQ", 0, {"memory_read": "load", "packed_multiply": "vector"}, ("PMULUDQ_MMXq_MEMq",
        "PMULUDQ_XMMdq_MEMdq",)),
    ("PMULUDQ", 0, {"packed_multiply": "vector"}, ("PMULUDQ_MMXq_MMXq", "PMULUDQ_XMMdq_XMMdq",)),
    ("POPCNT", 0, {"memory_read": "load", "popcnt": "alu"}, ("POPCNT_GPRv_MEMv",)),
    ("POPCNT", 0, {"popcnt": "alu"}, ("POPCNT_GPRv_GPRv",)),
    ("POR", 0, {"memory_read": "load", "packed_or": "vector"}, ("POR_XMMdq_MEMdq",
        "POR_MMXq_MEMq",)),
    ("POR", 0, {"packed_or": "vector"}, ("POR_XMMdq_XMMdq", "POR_MMXq_MMXq",)),
    ("PSADBW", 0, {"memory_read": "load", "mxmmsad": "vector"}, ("PSADBW_XMMdq_MEMdq",)),
    ("PSADBW", 0, {"memory_read": "load", "packed_sad": "vector"}, ("PSADBW_MMXq_MEMq",)),
    ("PSADBW", 0, {"mxmmsad": "vector"}, ("PSADBW_XMMdq_XMMdq",)),
    ("PSADBW", 0, {"packed_sad": "vector"}, ("PSADBW_MMXq_MMXq",)),
    ("PSHUFB", 0, {"memory_read": "load"}, ("PSHUFB_MMXq_MEMq",)),
    ("PSHUFB", 0, {"memory_read": "load", "mxmmpshufb": "shuffle"},
        ("PSHUFB_XMMdq_MEMdq",)),
    ("PSHUFB", 0, {"mxmmpshufb": "shuffle"}, ("PSHUFB_XMMdq_XMMdq",)),
    ("PSHUFD", 0, {"memory_read": "load", "mxmmshuffle": "shuffle"},
        ("PSHUFD_XMMdq_MEMdq_IMMb",)),
    ("PSHUFD", 0, {"mxmmshuffle": "shuffle"}, ("PSHUFD_XMMdq_XMMdq_IMMb",)),
    ("PSHUFHW", 0, {"memory_read": "load", "mxmmwordshuffle": "shuffle"},
        ("PSHUFHW_XMMdq_MEMdq_IMMb",)),
    ("PSHUFHW", 0, {"mxmmwordshuffle": "shuffle"}, ("PSHUFHW_XMMdq_XMMdq_IMMb",)),
    ("PSHUFLW", 0, {"memory_read": "load", "mxmmwordshuffle": "shuffle"},
        ("PSHUFLW_XMMdq_MEMdq_IMMb",)),
    ("PSHUFLW", 0, {"mxmmwordshuffle": "shuffle"}, ("PSHUFLW_XMMdq_XMMdq_IMMb",)),
    ("PSHUFW", 0, {"memory_read": "load", "shuffle": "shuffle"}, ("PSHUFW_MMXq_MEMq_IMMb",)),
    ("PSHUFW", 0, {"shuffle": "shuffle"}, ("PSHUFW_MMXq_MMXq_IMMb",)),
    ("PSIGNB", 0, {"memory_read": "load", "packed_sign": "vector"}, ("PSIGNB_MMXq_MEMq",
        "PSIGNB_XMMdq_MEMdq",)),
    ("PSIGNB", 0, {"packed_sign": "vector"}, ("PSIGNB_MMXq_MMXq", "PSIGNB_XMMdq_XMMdq",)),
    ("PSIGND", 0, {"memory_read": "load", "packed_sign": "vector"}, ("PSIGND_MMXq_MEMq",
        "PSIGND_XMMdq_MEMdq",)),
    ("PSIGND", 0, {"packed_sign": "vector"}, ("PSIGND_MMXq_MMXq", "PSIGND_XMMdq_XMMdq",)),
    ("PSIGNW", 0, {"memory_read": "load", "packed_sign": "vector"}, ("PSIGNW_MMXq_MEMq",
        "PSIGNW_XMMdq_MEMdq",)),
    ("PSIGNW", 0, {"packed_sign": "vector"}, ("PSIGNW_MMXq_MMXq", "PSIGNW_XMMdq_XMMdq",)),
    ("PSLLD", 0, {"memory_read": "load", "mxmmsll": "vector"}, ("PSLLD_XMMdq_MEMdq",)),
    ("PSLLD", 0, {"memory_read": "load", "packed_shift_left": "vector"}, ("PSLLD_MMXq_MEMq",)),
    ("PSLLD", 0, {"mslli": "vector"}, ("PSLLD_MMXq_IMMb",)),
    ("PSLLD", 0, {"mxmmshiftcount": "shuffle", "mxmmsll": "vector"}, ("PSLLD_XMMdq_XMMdq",)),
    ("PSLLD", 0, {"mxmmslli": "vector"}, ("PSLLD_XMMdq_IMMb",)),
    ("PSLLD", 0, {"packed_shift_left": "vector"}, ("PSLLD_MMXq_MMXq",)),
    ("PSLLDQ", 0, {"mxmmshlbytes": "shuffle"}, ("PSLLDQ_XMMdq_IMMb",)),
    ("PSLLQ", 0, {"memory_read": "load", "mxmmsll": "vector"}, ("PSLLQ_XMMdq_MEMdq",)),
    ("PSLLQ", 0, {"memory_read": "load", "packed_shift_left": "vector"}, ("PSLLQ_MMXq_MEMq",)),
    ("PSLLQ", 0, {"mslli": "vector"}, ("PSLLQ_MMXq_IMMb",)),
    ("PSLLQ", 0, {"mxmmshiftcount": "shuffle", "mxmmsll": "vector"}, ("PSLLQ_XMMdq_XMMdq",)),
    ("PSLLQ", 0, {"mxmmslli": "vector"}, ("PSLLQ_XMMdq_IMMb",)),
    ("PSLLQ", 0, {"packed_shift_left": "vector"}, ("PSLLQ_MMXq_MMXq",)),
    ("PSLLW", 0, {"memory_read": "load", "mxmmsll": "vector"}, ("PSLLW_XMMdq_MEMdq",)),
    ("PSLLW", 0, {"memory_read": "load", "packed_shift_left": "vector"}, ("PSLLW_MMXq_MEMq",)),
    ("PSLLW", 0, {"mslli": "vector"}, ("PSLLW_MMXq_IMMb",)),
    ("PSLLW", 0, {"mxmmshiftcount": "shuffle", "mxmmsll": "vector"}, ("PSLLW_XMMdq_XMMdq",)),
    ("PSLLW", 0, {"mxmmslli": "vector"}, ("PSLLW_XMMdq_IMMb",)),
    ("PSLLW", 0, {"packed_shift_left": "vector"}, ("PSLLW_MMXq_MMXq",)),
    ("PSRAD", 0, {"memory_read": "load", "mxmmsra": "vector"}, ("PSRAD_XMMdq_MEMdq",)),
    ("PSRAD", 0, {"memory_read": "load", "packed_shift_arithmetic": "vector"},
        ("PSRAD_MMXq_MEMq",)),
    ("PSRAD", 0, {"msrai": "vector"}, ("PSRAD_MMXq_IMMb",)),
    ("PSRAD", 0, {"mxmmshiftcount": "shuffle", "mxmmsra": "vector"}, ("PSRAD_XMMdq_XMMdq",)),
    ("PSRAD", 0, {"mxmmsrai": "vector"}, ("PSRAD_XMMdq_IMMb",)),
    ("PSRAD", 0, {"packed_shift_arithmetic": "vector"}, ("PSRAD_MMXq_MMXq",)),
    ("PSRAW", 0, {"memory_read": "load", "mxmmsra": "vector"}, ("PSRAW_XMMdq_MEMdq",)),
    ("PSRAW", 0, {"memory_read": "load", "packed_shift_arithmetic": "vector"},
        ("PSRAW_MMXq_MEMq",)),
    ("PSRAW", 0, {"msrai": "vector"}, ("PSRAW_MMXq_IMMb",)),
    ("PSRAW", 0, {"mxmmshiftcount": "shuffle", "mxmmsra": "vector"}, ("PSRAW_XMMdq_XMMdq",)),
    ("PSRAW", 0, {"mxmmsrai": "vector"}, ("PSRAW_XMMdq_IMMb",)),
    ("PSRAW", 0, {"packed_shift_arithmetic": "vector"}, ("PSRAW_MMXq_MMXq",)),
    ("PSRLD", 0, {"memory_read": "load", "mxmmsrl": "vector"}, ("PSRLD_XMMdq_MEMdq",)),
    ("PSRLD", 0, {"memory_read": "load", "packed_shift_right": "vector"}, ("PSRLD_MMXq_MEMq",)),
    ("PSRLD", 0, {"msrli": "vector"}, ("PSRLD_MMXq_IMMb",)),
    ("PSRLD", 0, {"mxmmshiftcount": "shuffle", "mxmmsrl": "vector"}, ("PSRLD_XMMdq_XMMdq",)),
    ("PSRLD", 0, {"mxmmsrli": "vector"}, ("PSRLD_XMMdq_IMMb",)),
    ("PSRLD", 0, {"packed_shift_right": "vector"}, ("PSRLD_MMXq_MMXq",)),
    ("PSRLDQ", 0, {"mxmmshrbytes": "shuffle"}, ("PSRLDQ_XMMdq_IMMb",)),
    ("PSRLQ", 0, {"memory_read": "load", "mxmmsrl": "vector"}, ("PSRLQ_XMMdq_MEMdq",)),
    ("PSRLQ", 0, {"memory_read": "load", "packed_shift_right": "vector"}, ("PSRLQ_MMXq_MEMq",)),
    ("PSRLQ", 0, {"msrli": "vector"}, ("PSRLQ_MMXq_IMMb",)),
    ("PSRLQ", 0, {"mxmmshiftcount": "shuffle", "mxmmsrl": "vector"}, ("PSRLQ_XMMdq_XMMdq",)),
    ("PSRLQ", 0, {"mxmmsrli": "vector"}, ("PSRLQ_XMMdq_IMMb",)),
    ("PSRLQ", 0, {"packed_shift_right": "vector"}, ("PSRLQ_MMXq_MMXq",)),
    ("PSRLW", 0, {"memory_read": "load", "mxmmsrl": "vector"}, ("PSRLW_XMMdq_MEMdq",)),
    ("PSRLW", 0, {"memory_read": "load", "packed_shift_right": "vector"}, ("PSRLW_MMXq_MEMq",)),
    ("PSRLW", 0, {"msrli": "vector"}, ("PSRLW_MMXq_IMMb",)),
    ("PSRLW", 0, {"mxmmshiftcount": "shuffle", "mxmmsrl": "vector"}, ("PSRLW_XMMdq_XMMdq",)),
    ("PSRLW", 0, {"mxmmsrli": "vector"}, ("PSRLW_XMMdq_IMMb",)),
    ("PSRLW", 0, {"packed_shift_right": "vector"}, ("PSRLW_MMXq_MMXq",)),
    ("PSUBB", 0, {"memory_read": "load", "packed_sub": "vector"}, ("PSUBB_MMXq_MEMq",
        "PSUBB_XMMdq_MEMdq",)),
    ("PSUBB", 0, {"packed_sub": "vector"}, ("PSUBB_MMXq_MMXq", "PSUBB_XMMdq_XMMdq",)),
    ("PSUBD", 0, {"memory_read": "load", "packed_sub": "vector"}, ("PSUBD_MMXq_MEMq",
        "PSUBD_XMMdq_MEMdq",)),
    ("PSUBD", 0, {"packed_sub": "vector"}, ("PSUBD_MMXq_MMXq", "PSUBD_XMMdq_XMMdq",)),
    ("PSUBQ", 0, {"memory_read": "load", "packed_sub": "vector"}, ("PSUBQ_MMXq_MEMq",
        "PSUBQ_XMMdq_MEMdq",)),
    ("PSUBQ", 0, {"packed_sub": "vector"}, ("PSUBQ_MMXq_MMXq", "PSUBQ_XMMdq_XMMdq",)),
    ("PSUBSB", 0, {"memory_read": "load", "packed_sub": "vector"}, ("PSUBSB_MMXq_MEMq",
        "PSUBSB_XMMdq_MEMdq",)),
    ("PSUBSB", 0, {"packed_sub": "vector"}, ("PSUBSB_MMXq_MMXq", "PSUBSB_XMMdq_XMMdq",)),
    ("PSUBSW", 0, {"memory_read": "load", "packed_sub": "vector"}, ("PSUBSW_MMXq_MEMq",
        "PSUBSW_XMMdq_MEMdq",)),
    ("PSUBSW", 0, {"packed_sub": "vector"}, ("PSUBSW_MMXq_MMXq", "PSUBSW_XMMdq_XMMdq",)),
    ("PSUBUSB", 0, {"memory_read": "load", "packed_sub": "vector"}, ("PSUBUSB_MMXq_MEMq",
        "PSUBUSB_XMMdq_MEMdq",)),
    ("PSUBUSB", 0, {"packed_sub": "vector"}, ("PSUBUSB_MMXq_MMXq", "PSUBUSB_XMMdq_XMMdq",)),
    ("PSUBUSW", 0, {"memory_read": "load", "packed_sub": "vector"}, ("PSUBUSW_MMXq_MEMq",
        "PSUBUSW_XMMdq_MEMdq",)),
    ("PSUBUSW", 0, {"packed_sub": "vector"}, ("PSUBUSW_MMXq_MMXq", "PSUBUSW_XMMdq_XMMdq",)),
    ("PSUBW", 0, {"memory_read": "load", "packed_sub": "vector"}, ("PSUBW_MMXq_MEMq",
        "PSUBW_XMMdq_MEMdq",)),
    ("PSUBW", 0, {"packed_sub": "vector"}, ("PSUBW_MMXq_MMXq", "PSUBW_XMMdq_XMMdq",)),
    ("PTEST", 0, {"memory_read": "load"}, ("PTEST_XMMdq_MEMdq",)),
    ("PUNPCKHBW", 0, {"memory_read": "load", "packed_unpack": "shuffle"}, ("PUNPCKHBW_MMXq_MEMq",
        "PUNPCKHBW_XMMdq_MEMdq",)),
    ("PUNPCKHBW", 0, {"packed_unpack": "shuffle"}, ("PUNPCKHBW_MMXq_MMXd",
        "PUNPCKHBW_XMMdq_XMMq",)),
    ("PUNPCKHDQ", 0, {"memory_read": "load", "packed_unpack": "shuffle"}, ("PUNPCKHDQ_MMXq_MEMq",
        "PUNPCKHDQ_XMMdq_MEMdq",)),
    ("PUNPCKHDQ", 0, {"packed_unpack": "shuffle"}, ("PUNPCKHDQ_MMXq_MMXd",
        "PUNPCKHDQ_XMMdq_XMMq",)),
    ("PUNPCKHQDQ", 0, {"memory_read": "load", "packed_unpack": "shuffle"},
        ("PUNPCKHQDQ_XMMdq_MEMdq",)),
    ("PUNPCKHQDQ", 0, {"packed_unpack": "shuffle"}, ("PUNPCKHQDQ_XMMdq_XMMq",)),
    ("PUNPCKHWD", 0, {"memory_read": "load", "packed_unpack": "shuffle"}, ("PUNPCKHWD_MMXq_MEMq",
        "PUNPCKHWD_XMMdq_MEMdq",)),
    ("PUNPCKHWD", 0, {"packed_unpack": "shuffle"}, ("PUNPCKHWD_MMXq_MMXd",
        "PUNPCKHWD_XMMdq_XMMq",)),
    ("PUNPCKLBW", 0, {"memory_read": "load", "packed_unpack": "shuffle"}, ("PUNPCKLBW_MMXq_MEMd",
        "PUNPCKLBW_XMMdq_MEMdq",)),
    ("PUNPCKLBW", 0, {"packed_unpack": "shuffle"}, ("PUNPCKLBW_MMXq_MMXd",
        "PUNPCKLBW_XMMdq_XMMq",)),
    ("PUNPCKLDQ", 0, {"memory_read": "load", "packed_unpack": "shuffle"}, ("PUNPCKLDQ_MMXq_MEMd",
        "PUNPCKLDQ_XMMdq_MEMdq",)),
    ("PUNPCKLDQ", 0, {"packed_unpack": "shuffle"}, ("PUNPCKLDQ_MMXq_MMXd",
        "PUNPCKLDQ_XMMdq_XMMq",)),
    ("PUNPCKLQDQ", 0, {"memory_read": "load", "packed_unpack": "shuffle"},
        ("PUNPCKLQDQ_XMMdq_MEMdq",)),
    ("PUNPCKLQDQ", 0, {"packed_unpack": "shuffle"}, ("PUNPCKLQDQ_XMMdq_XMMq",)),
    ("PUNPCKLWD", 0, {"memory_read": "load", "packed_unpack": "shuffle"}, ("PUNPCKLWD_MMXq_MEMd",
        "PUNPCKLWD_XMMdq_MEMdq",)),
    ("PUNPCKLWD", 0, {"packed_unpack": "shuffle"}, ("PUNPCKLWD_MMXq_MMXd",
        "PUNPCKLWD_XMMdq_XMMq",)),
    ("PXOR", 0, {"memory_read": "load", "packed_xor": "vector"}, ("PXOR_MMXq_MEMq",
        "PXOR_XMMdq_MEMdq",)),
    ("PXOR", 0, {"packed_xor": "vector"}, ("PXOR_MMXq_MMXq", "PXOR_XMMdq_XMMdq",)),
    ("RCL", 0, {"carryinput": "alu", "rclonevalue": "alu", "rotateflagsimm": "alu"},
        ("RCL_GPR8_ONE", "RCL_GPRv_ONE",)),
    ("RCPPS", 0, {"memory_read": "load"}, ("RCPPS_XMMps_MEMps",)),
    ("RCPSS", 0, {"memory_read": "load", "mrcp": "vector"}, ("RCPSS_XMMss_MEMss",)),
    ("RCPSS", 0, {"mrcp": "vector"}, ("RCPSS_XMMss_XMMss",)),
    ("RCR", 0, {"carryinput": "alu", "rcronevalue": "alu", "rotateflagsimm": "alu"},
        ("RCR_GPR8_ONE", "RCR_GPRv_ONE",)),
    ("ROL", 0, {"memory_read": "load", "rolvalue": "alu", "rotateflags": "alu", "memory_store":
        "store_address"}, ("ROL_MEMb_CL", "ROL_MEMv_CL",)),
    ("ROL", 0, {"memory_read": "load", "rolvaluei": "alu", "rotateflagsimm": "alu",
        "memory_store": "store_address"}, ("ROL_MEMb_IMMb", "ROL_MEMv_IMMb",)),
    ("ROL", 0, {"roli": "alu"}, ("ROL_GPR8_IMMb", "ROL_GPRv_IMMb",)),
    ("ROL", 0, {"rolvalue": "alu", "rotateflags": "alu"}, ("ROL_GPR8_CL", "ROL_GPRv_CL",)),
    ("ROL", 0, {"rolvaluei": "alu", "rotateflagsimm": "alu"}, ("ROL_GPR8_ONE", "ROL_GPRv_ONE",)),
    ("ROR", 0, {"memory_read": "load", "rorvalue": "alu", "rotateflags": "alu", "memory_store":
        "store_address"}, ("ROR_MEMb_CL", "ROR_MEMv_CL",)),
    ("ROR", 0, {"memory_read": "load", "rorvaluei": "alu", "rotateflagsimm": "alu",
        "memory_store": "store_address"}, ("ROR_MEMb_IMMb", "ROR_MEMv_IMMb",)),
    ("ROR", 0, {"rori": "alu"}, ("ROR_GPRv_IMMb",)),
    ("ROR", 0, {"rorvalue": "alu", "rotateflags": "alu"}, ("ROR_GPR8_CL", "ROR_GPRv_CL",)),
    ("ROR", 0, {"rorvaluei": "alu", "rotateflagsimm": "alu"}, ("ROR_GPR8_ONE", "ROR_GPRv_ONE",)),
    ("RORX", 0, {"memory_read": "load", "rorxvaluei": "alu"}, ("RORX_GPR32d_MEMd_IMMb",
        "RORX_GPR64q_MEMq_IMMb",)),
    ("RORX", 0, {"rorxvaluei": "alu"}, ("RORX_GPR32d_GPR32d_IMMb", "RORX_GPR64q_GPR64q_IMMb",)),
    ("ROUNDPD", 0, {"memory_read": "load"}, ("ROUNDPD_XMMpd_MEMpd_IMMb",)),
    ("ROUNDPS", 0, {"memory_read": "load"}, ("ROUNDPS_XMMps_MEMps_IMMb",)),
    ("ROUNDSD", 0, {"memory_read": "load"}, ("ROUNDSD_XMMq_MEMq_IMMb",)),
    ("ROUNDSS", 0, {"memory_read": "load"}, ("ROUNDSS_XMMd_MEMd_IMMb",)),
    ("RSQRTPS", 0, {"memory_read": "load"}, ("RSQRTPS_XMMps_MEMps",)),
    ("RSQRTSS", 0, {"memory_read": "load", "mrsqrtlow": "vector"}, ("RSQRTSS_XMMss_MEMss",)),
    ("RSQRTSS", 0, {"mrsqrtlow": "vector"}, ("RSQRTSS_XMMss_XMMss",)),
    ("SAR", 0, {"memory_read": "load", "memory_store": "store_address"}, ("SAR_MEMb_CL",
        "SAR_MEMv_CL",)),
    ("SAR", 0, {"memory_read": "load", "srai": "alu", "memory_store": "store_address"},
        ("SAR_MEMb_IMMb", "SAR_MEMv_IMMb",)),
    ("SAR", 0, {"srai": "alu"}, ("SAR_GPR8_ONE", "SAR_GPRv_ONE", "SAR_GPR8_IMMb",
        "SAR_GPRv_IMMb",)),
    ("SARX", 0, {"memory_read": "load", "sarxvalue": "alu"}, ("SARX_GPR32d_MEMd_GPR32d",
        "SARX_GPR64q_MEMq_GPR64q",)),
    ("SARX", 0, {"sarxvalue": "alu"}, ("SARX_GPR32d_GPR32d_GPR32d",
        "SARX_GPR64q_GPR64q_GPR64q",)),
    ("SBB", 0, {"carryinput": "alu", "memory_read": "load", "sbbdata": "alu", "sbbresultflags":
        "alu", "memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("SBB_MEMb_GPR8", "SBB_MEMv_GPRv",)),
    ("SBB", 0, {"integer_sbb": "alu"}, ("SBB_GPR8_GPR8_18", "SBB_GPR8_GPR8_1A",
        "SBB_GPRv_GPRv_19", "SBB_GPRv_GPRv_1B",)),
    ("SBB", 0, {"integer_sbb_immediate": "alu"}, ("SBB_AL_IMMb", "SBB_GPR8_IMMb_80r3",
        "SBB_GPRv_IMMb", "SBB_GPRv_IMMz",)),
    ("SBB", 0, {"memory_read": "load", "integer_sbb": "alu"}, ("SBB_GPR8_MEMb",
        "SBB_GPRv_MEMv",)),
    ("SBB", 0, {"memory_read": "load", "sbbimmdatai": "alu", "sbbimmresultflagsi": "alu",
        "memory_store": "store_address", "memory_store_address": "store_address",
        "memory_store_data": "store_data"}, ("SBB_MEMb_IMMb_80r3", "SBB_MEMv_IMMb",
        "SBB_MEMv_IMMz",)),
    ("SETB", 0, {"setbvalue": "alu"}, ("SETB_GPR8",)),
    ("SETB", 0, {"setbvalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETB_MEMb",)),
    ("SETBE", 0, {"conditionbe": "alu", "setcondition": "alu"}, ("SETBE_GPR8",)),
    ("SETBE", 0, {"conditionbe": "alu", "setcondition": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"},
        ("SETBE_MEMb",)),
    ("SETL", 0, {"setlvalue": "alu"}, ("SETL_GPR8",)),
    ("SETL", 0, {"setlvalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETL_MEMb",)),
    ("SETLE", 0, {"setlevalue": "alu"}, ("SETLE_GPR8",)),
    ("SETLE", 0, {"setlevalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETLE_MEMb",)),
    ("SETNB", 0, {"setnbvalue": "alu"}, ("SETNB_GPR8",)),
    ("SETNB", 0, {"setnbvalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETNB_MEMb",)),
    ("SETNBE", 0, {"conditionnbe": "alu", "setcondition": "alu"}, ("SETNBE_GPR8",)),
    ("SETNBE", 0, {"conditionnbe": "alu", "setcondition": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"},
        ("SETNBE_MEMb",)),
    ("SETNL", 0, {"setnlvalue": "alu"}, ("SETNL_GPR8",)),
    ("SETNL", 0, {"setnlvalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETNL_MEMb",)),
    ("SETNLE", 0, {"setnlevalue": "alu"}, ("SETNLE_GPR8",)),
    ("SETNLE", 0, {"setnlevalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETNLE_MEMb",)),
    ("SETNO", 0, {"setnovalue": "alu"}, ("SETNO_GPR8",)),
    ("SETNO", 0, {"setnovalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETNO_MEMb",)),
    ("SETNP", 0, {"setnpvalue": "alu"}, ("SETNP_GPR8",)),
    ("SETNP", 0, {"setnpvalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETNP_MEMb",)),
    ("SETNS", 0, {"setnsvalue": "alu"}, ("SETNS_GPR8",)),
    ("SETNS", 0, {"setnsvalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETNS_MEMb",)),
    ("SETNZ", 0, {"setnzvalue": "alu"}, ("SETNZ_GPR8",)),
    ("SETNZ", 0, {"setnzvalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETNZ_MEMb",)),
    ("SETO", 0, {"setovalue": "alu"}, ("SETO_GPR8",)),
    ("SETO", 0, {"setovalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETO_MEMb",)),
    ("SETP", 0, {"setpvalue": "alu"}, ("SETP_GPR8",)),
    ("SETP", 0, {"setpvalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETP_MEMb",)),
    ("SETS", 0, {"setsvalue": "alu"}, ("SETS_GPR8",)),
    ("SETS", 0, {"setsvalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETS_MEMb",)),
    ("SETZ", 0, {"setzvalue": "alu"}, ("SETZ_GPR8",)),
    ("SETZ", 0, {"setzvalue": "alu", "memory_store_address":
        "store_address", "memory_store_data": "store_data"}, ("SETZ_MEMb",)),
    ("SHL", 0, {"memory_read": "load", "memory_store": "store_address"}, ("SHL_MEMb_CL_D2r4",
        "SHL_MEMv_CL_D3r4",)),
    ("SHL", 0, {"memory_read": "load", "slli": "alu", "memory_store": "store_address"},
        ("SHL_MEMb_IMMb_C0r4", "SHL_MEMv_IMMb_C1r4",)),
    ("SHL", 0, {"slli": "alu"}, ("SHL_GPR8_IMMb_C0r4", "SHL_GPR8_ONE_D0r4", "SHL_GPRv_IMMb_C1r4",
        "SHL_GPRv_ONE_D1r4",)),
    ("SHLD", 0, {"memory_read": "load", "memory_store": "store_address"},
        ("SHLD_MEMv_GPRv_IMMb",)),
    ("SHLD", 0, {"sldimmediate": "double_shift"}, ("SHLD_GPRv_GPRv_IMMb",)),
    ("SHLX", 0, {"memory_read": "load", "shlxvalue": "alu"}, ("SHLX_GPR32d_MEMd_GPR32d",
        "SHLX_GPR64q_MEMq_GPR64q",)),
    ("SHLX", 0, {"shlxvalue": "alu"}, ("SHLX_GPR32d_GPR32d_GPR32d",
        "SHLX_GPR64q_GPR64q_GPR64q",)),
    ("SHR", 0, {"memory_read": "load", "memory_store": "store_address"}, ("SHR_MEMb_CL",
        "SHR_MEMv_CL",)),
    ("SHR", 0, {"memory_read": "load", "srli": "alu", "memory_store": "store_address"},
        ("SHR_MEMb_IMMb", "SHR_MEMv_IMMb",)),
    ("SHR", 0, {"srli": "alu"}, ("SHR_GPR8_ONE", "SHR_GPRv_ONE", "SHR_GPR8_IMMb",
        "SHR_GPRv_IMMb",)),
    ("SHRD", 0, {"memory_read": "load", "memory_store": "store_address"},
        ("SHRD_MEMv_GPRv_IMMb",)),
    ("SHRX", 0, {"memory_read": "load", "shrxvalue": "alu"}, ("SHRX_GPR32d_MEMd_GPR32d",
        "SHRX_GPR64q_MEMq_GPR64q",)),
    ("SHRX", 0, {"shrxvalue": "alu"}, ("SHRX_GPR32d_GPR32d_GPR32d",
        "SHRX_GPR64q_GPR64q_GPR64q",)),
    ("SHUFPD", 0, {"memory_read": "load", "mxmmshuffle": "shuffle"},
        ("SHUFPD_XMMpd_MEMpd_IMMb",)),
    ("SHUFPD", 0, {"mxmmshuffle": "shuffle"}, ("SHUFPD_XMMpd_XMMpd_IMMb",)),
    ("SHUFPS", 0, {"memory_read": "load", "mxmmshuffle": "shuffle"},
        ("SHUFPS_XMMps_MEMps_IMMb",)),
    ("SHUFPS", 0, {"mxmmshuffle": "shuffle"}, ("SHUFPS_XMMps_XMMps_IMMb",)),
    ("SQRTPD", 0, {"memory_read": "load", "mxmmsqrtf": "fp_divider"}, ("SQRTPD_XMMpd_MEMpd",)),
    ("SQRTPD", 0, {"mxmmsqrtf": "fp_divider"}, ("SQRTPD_XMMpd_XMMpd",)),
    ("SQRTPS", 0, {"memory_read": "load", "mxmmsqrtf": "fp_divider"}, ("SQRTPS_XMMps_MEMps",)),
    ("SQRTPS", 0, {"mxmmsqrtf": "fp_divider"}, ("SQRTPS_XMMps_XMMps",)),
    ("SQRTSD", 0, {"memory_read": "load", "mxmmsqrtd": "fp_divider"}, ("SQRTSD_XMMsd_MEMsd",)),
    ("SQRTSD", 0, {"mxmmsqrtd": "fp_divider"}, ("SQRTSD_XMMsd_XMMsd",)),
    ("SQRTSS", 0, {"memory_read": "load", "mxmmsqrtss": "fp_divider"}, ("SQRTSS_XMMss_MEMss",)),
    ("SQRTSS", 0, {"mxmmsqrtss": "fp_divider"}, ("SQRTSS_XMMss_XMMss",)),
    ("STMXCSR", 0, {"rdval": "integer_alu", "mov": "integer_alu"},
        ("STMXCSR_MEMd",)),
    ("SUB", 0, {"integer_sub": "alu"}, ("SUB_GPR8_GPR8_28", "SUB_GPR8_GPR8_2A",
        "SUB_GPRv_GPRv_29", "SUB_GPRv_GPRv_2B",)),
    ("SUB", 0, {"integer_sub_immediate": "alu", "memory_read": "load",
        "memory_store_address": "store_address", "memory_store_data": "store_data"},
        ("SUB_MEMb_IMMb_80r5", "SUB_MEMv_IMMz", "SUB_MEMv_IMMb",)),
    ("SUB", 0, {"integer_sub_immediate": "alu"}, ("SUB_AL_IMMb", "SUB_GPR8_IMMb_80r5",
        "SUB_GPRv_IMMb", "SUB_GPRv_IMMz",)),
    ("SUB", 0, {"memory_read": "load", "integer_sub": "alu"}, ("SUB_GPR8_MEMb",
        "SUB_GPRv_MEMv",)),
    ("SUB", 0, {"memory_read": "load", "memory_store_address": "store_address",
        "memory_store_data": "store_data", "integer_sub": "alu"}, ("SUB_MEMb_GPR8",
        "SUB_MEMv_GPRv",)),
    ("SUBPD", 0, {"memory_read": "load", "mxmmsubf": "fp_pipeline"}, ("SUBPD_XMMpd_MEMpd",)),
    ("SUBPD", 0, {"mxmmsubf": "fp_pipeline"}, ("SUBPD_XMMpd_XMMpd",)),
    ("SUBPS", 0, {"memory_read": "load", "mxmmsubf": "fp_pipeline"}, ("SUBPS_XMMps_MEMps",)),
    ("SUBPS", 0, {"mxmmsubf": "fp_pipeline"}, ("SUBPS_XMMps_XMMps",)),
    ("SUBSD", 0, {"memory_read": "load", "mxmmsubs": "fp_pipeline"}, ("SUBSD_XMMsd_MEMsd",)),
    ("SUBSD", 0, {"mxmmsubs": "fp_pipeline"}, ("SUBSD_XMMsd_XMMsd",)),
    ("SUBSS", 0, {"memory_read": "load", "mxmmsubs": "fp_pipeline"}, ("SUBSS_XMMss_MEMss",)),
    ("SUBSS", 0, {"mxmmsubs": "fp_pipeline"}, ("SUBSS_XMMss_XMMss",)),
    ("SUB_LOCK", 0, {"integer_sub": "alu", "integer_sub_immediate": "alu", "memory_read": "load",
        "memory_store": "store_address"}, ("SUB_LOCK_MEMb_IMMb_80r5", "SUB_LOCK_MEMb_IMMb_82r5",
        "SUB_LOCK_MEMv_IMMb", "SUB_LOCK_MEMv_IMMz",)),
    ("SUB_LOCK", 0, {"integer_sub": "alu", "memory_read": "load", "memory_store":
        "store_address"}, ("SUB_LOCK_MEMb_GPR8", "SUB_LOCK_MEMv_GPRv",)),
    ("TEST", 0, {"memory_read": "load", "testf": "alu"}, ("TEST_MEMb_GPR8", "TEST_MEMv_GPRv",)),
    ("TEST", 0, {"testf": "alu"}, ("TEST_GPR8_GPR8", "TEST_GPRv_GPRv",)),
    ("TEST", 0, {"testfi": "alu"}, ("TEST_AL_IMMb",)),
    ("TZCNT", 0, {"memory_read": "load", "tzcntvalue": "alu"}, ("TZCNT_GPRv_MEMv",)),
    ("TZCNT", 0, {"tzcntvalue": "alu"}, ("TZCNT_GPRv_GPRv",)),
    ("UCOMISD", 0, {"mcmpf2rf": "vector"}, ("UCOMISD_XMMsd_XMMsd",)),
    ("UCOMISD", 0, {"memory_read": "load", "mcmpf2rf": "vector"}, ("UCOMISD_XMMsd_MEMsd",)),
    ("UCOMISS", 0, {"mcmpf2rf": "vector"}, ("UCOMISS_XMMss_XMMss",)),
    ("UCOMISS", 0, {"memory_read": "load", "mcmpf2rf": "vector"}, ("UCOMISS_XMMss_MEMss",)),
    ("UNPCKHPD", 0, {"memory_read": "load"}, ("UNPCKHPD_XMMpd_MEMdq",)),
    ("UNPCKHPS", 0, {"memory_read": "load"}, ("UNPCKHPS_XMMps_MEMdq",)),
    ("UNPCKLPD", 0, {"memory_read": "load"}, ("UNPCKLPD_XMMpd_MEMdq",)),
    ("UNPCKLPS", 0, {"memory_read": "load"}, ("UNPCKLPS_XMMps_MEMdq",)),
    ("XADD", 0, {"add": "alu", "mov": "alu"}, ("XADD_GPR8_GPR8", "XADD_GPRv_GPRv",)),
    ("XCHG", 0, {"mov": "alu"}, ("XCHG_GPR8_GPR8", "XCHG_GPRv_GPRv",)),
    ("XOR", 0, {"integer_xor": "alu"}, ("XOR_GPR8_GPR8_30", "XOR_GPR8_GPR8_32",
        "XOR_GPRv_GPRv_31", "XOR_GPRv_GPRv_33",)),
    ("XOR", 0, {"integer_xor_immediate": "alu"}, ("XOR_AL_IMMb", "XOR_GPR8_IMMb_80r6",
        "XOR_GPRv_IMMb", "XOR_GPRv_IMMz",)),
    ("XOR", 0, {"memory_read": "load", "integer_xor": "alu"}, ("XOR_GPR8_MEMb",
        "XOR_GPRv_MEMv",)),
    ("XOR", 0, {"memory_read": "load", "memory_store": "store_address", "integer_xor": "alu",
        "integer_xor_immediate": "alu"}, ("XOR_MEMb_IMMb_80r6", "XOR_MEMv_IMMb",
        "XOR_MEMv_IMMz",)),
    ("XOR", 0, {"memory_read": "load", "memory_store_address": "store_address",
        "memory_store_data": "store_data", "integer_xor": "alu"}, ("XOR_MEMb_GPR8",
        "XOR_MEMv_GPRv",)),
    ("XORPD", 0, {"memory_read": "load", "packed_xor": "vector"}, ("XORPD_XMMxuq_MEMxuq",)),
    ("XORPD", 0, {"packed_xor": "vector"}, ("XORPD_XMMxuq_XMMxuq",)),
    ("XORPS", 0, {"memory_read": "load", "packed_xor": "vector"}, ("XORPS_XMMxud_MEMxud",)),
    ("XORPS", 0, {"packed_xor": "vector"}, ("XORPS_XMMxud_XMMxud",)),
)


def _merge(base, override):
    result = base.copy()
    for key, value in override.items():
        if isinstance(value, dict) and key in result:
            value = _merge(result[key], value)
        result[key] = value
    return result


# Native actions can name a group for statistics (e.g. fp_pipeline).
# Their opcode still chooses the physical service at issue.
# A native fixed-latency grant and an explicit action can share a service.
UNITS = tuple(dict.fromkeys((*ACTION_SERVICES.values(), *NATIVE)))
NON_PIPELINED = ("integer_divide_step", "fp_long")


def _ports(context, ports):
    if (not isinstance(ports, list) or not ports or
            any(type(p) is not int or not 0 <= p < 12 for p in ports) or
            len(ports) != len(set(ports))):
        raise ValueError(f"{context}: invalid execution ports")
    return ports


def _cycles(context, value):
    if type(value) is not int or value < 1:
        raise ValueError(f"{context}: expected a positive cycle count")
    return value


def _compile(form, width, name, domain, params, services):
    key = f"{form}.{name}"
    rule = params.get(name, {})
    if not isinstance(rule, dict):
        raise ValueError(f"{key}: expected numeric timing fields")
    native = domain in NATIVE
    fields = {"ports", "interval", "publishAt"}
    if not native:
        fields.update(("executionCycles", "edgeLatencies"))
    if domain == "store_data":
        fields.add("foldedInputCycles")
    if domain == "alu":
        fields.update(("foldedInputCycles", "foldedIssueCycles"))
    if name == "scalar_convert":
        fields.add("sourceToResult")
    extra = rule.keys() - fields
    if extra:
        raise ValueError(f"{key}: unknown timing fields {sorted(extra)}")

    unit = domain if native else ACTION_SERVICES[domain]
    service = services.get(unit, {}) if native else services[unit]
    ports = [] if native else service["ports"]
    if "ports" in rule:
        ports = _ports(key, rule["ports"])
        if "ports" in service and not set(ports) <= set(service["ports"]):
            raise ValueError(f"{key}: port outside {domain}")
    interval = 0 if native else service.get("interval", 1)
    for field in ("foldedInputCycles", "foldedIssueCycles"):
        value = rule.get(field, 0)
        if type(value) is not int or value < 0:
            raise ValueError(f"{key}: invalid {field}")
    for field in ("interval", "publishAt", "executionCycles"):
        if field in rule:
            _cycles(f"{key}.{field}", rule[field])

    edges = rule.get("edgeLatencies", {})
    if "sourceToResult" in rule:
        # Only this path has a measured total and one unknown serial edge.
        if "edgeLatencies" in rule:
            raise ValueError(f"{key}: ambiguous sourceToResult")
        total = rule["sourceToResult"]
        tail = (params.get("scalar_merge", {}).get("edgeLatencies", {})
                .get("converted", {}).get("result"))
        if (type(total) is not int or type(tail) is not int or tail <= 0 or
                total - tail < rule.get("executionCycles", 1) or
                tail < params["scalar_merge"].get("executionCycles", 1)):
            raise ValueError(f"{key}: invalid conversion path")
        edges = {"source": {"converted": total - tail}}
    if not isinstance(edges, dict) or (not native and bool(edges) == ("publishAt" in rule)):
        raise ValueError(f"{key}: specify edges or a uniform result cycle")
    inputs, outputs, latencies = [], [], []
    for src, targets in edges.items():
        if not isinstance(src, str) or not src or not isinstance(targets, dict) or not targets:
            raise ValueError(f"{key}: invalid input role")
        for dst, delay in targets.items():
            if not isinstance(dst, str) or not dst:
                raise ValueError(f"{key}: invalid output role")
            inputs.append(src)
            outputs.append(dst)
            latencies.append(_cycles(key, delay))
    return dict(form=form, operandBytes=width, action=name, unit=UNITS.index(unit),
                nativeService=native, ports=ports, interval=rule.get("interval", interval),
                executionCycles=rule.get("executionCycles", 1),
                foldedInputCycles=rule.get("foldedInputCycles", 0),
                foldedIssueCycles=rule.get("foldedIssueCycles", 0),
                publishAt=rule.get("publishAt", 0),
                edgeInputs=inputs, edgeOutputs=outputs, edgeLatencies=latencies)


def resolve(services, families, instructions):
    """Compile numeric overrides once per board, before constructing cores."""
    missing = (set(ACTION_SERVICES.values()) | set(NON_PIPELINED)) - services.keys()
    if missing:
        raise ValueError(f"missing services {sorted(missing)}")
    physical = {}
    for name, service in services.items():
        required = {"ports", "interval"} if name in ACTION_ONLY else {"ports", "latency"}
        if required - service.keys() or service.keys() - required - {"interval"}:
            raise ValueError(f"{name}: invalid service fields")
        _ports(name, service["ports"])
        for field in ("latency", "interval"):
            if field in service:
                _cycles(name, service[field])
        if name not in ACTION_ONLY:
            physical[name] = dict(service)
            if name in NON_PIPELINED:
                physical[name]["pipelined"] = False

    supported, forms = {}, {}
    for family, width, bindings, encodings in BINDINGS:
        supported.setdefault(family, set()).update(bindings)
        for form in encodings:
            owner, variants = forms.setdefault(form, (family, {}))
            entries = variants.setdefault(width, {})
            if owner != family or entries.keys() & bindings.keys():
                raise ValueError(f"{form}: ambiguous binding at width {width}")
            entries.update(bindings)
    for family, defaults in families.items():
        if family not in supported or defaults.keys() - supported[family]:
            raise ValueError(f"{family}: unknown action or family")
    if instructions.keys() - forms.keys():
        raise ValueError(f"unknown instruction forms {sorted(instructions.keys() - forms.keys())}")

    actions = []
    for form, (family, variants) in forms.items():
        local, widths = {}, {}
        for key, value in instructions.get(form, {}).items():
            if str(key).isdigit():
                width = int(key)
                if width not in (1, 2, 4, 8) or width in widths:
                    raise ValueError(f"{form}: invalid or duplicate width {key}")
                widths[width] = value
            else:
                local[key] = value
        if local.keys() - set().union(*variants.values()):
            raise ValueError(f"{form}: unknown action in form override")
        defaults = _merge(families.get(family, {}), local)
        for width in sorted(variants.keys() | widths.keys()):
            bindings = {**variants.get(0, {}), **variants.get(width, {})}
            overrides = widths.get(width, {})
            if not bindings or overrides.keys() - bindings.keys():
                raise ValueError(f"{form}: invalid width or action {width}")
            params = _merge(defaults, overrides)
            for name, domain in bindings.items():
                actions.append(_compile(form, width, name, domain, params, services))
    return physical, actions


def install(cpus, actions):
    """Share resolved rules within one board. Each decoder indexes by XED form."""
    from m5.objects import X86InstructionAction

    # Group after applying every family, form and width override. Only
    # the form may differ. Compare all fields, including the ordered edges.
    by_action = {}
    for spec in actions:
        rule = spec.copy()
        form = rule.pop("form")
        variants = by_action.setdefault(rule["action"], [])
        for timing, forms in variants:
            if timing == rule:
                forms.append(form)
                break
        else:
            variants.append((rule, [form]))

    entries = [
        X86InstructionAction(form=forms, **timing)
        for variants in by_action.values()
        for timing, forms in variants
    ]
    # The first decoder parents the objects, the others reference them.
    for cpu in cpus:
        cpu.executionFUPool.instructionUnits = list(UNITS)
        for decoder in cpu.decoder:
            decoder.actions = entries
