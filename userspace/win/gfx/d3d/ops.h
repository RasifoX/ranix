/* SPDX-License-Identifier: EUPL-1.2 */
/*
 * ops.h: the instructions of shader model 4 and 5.
 *
 * Numbers and names: d3d12TokenizedProgramFormat.hpp of Microsoft's DirectX
 * specifications (MIT), meaning: Direct3D 11.3 functional specification, 22.
 *
 *   OP(number, name, text, operands, glsl)
 *
 * operands: a letter each, results first, then "=", then sources.
 *   f float  i int  u unsigned  d double  b bits of any type  m mask (0 or ~0)
 *   t resource  s sampler  g unordered access view or shared memory  x result
 *   of a resource (its declared type)  . a register without components
 * glsl: the expression for operations that work component by component; $1, $2
 * and $3 are the sources. 0: glsl.cpp has a case of its own.
 */
#define D3D_OPS(OP) \
OP(0, ADD, "add", "f=ff", "$1 + $2") \
OP(1, AND, "and", "u=uu", "$1 & $2") \
OP(2, BREAK, "break", "=", 0) \
OP(3, BREAKC, "breakc", "=u", 0) \
OP(4, CALL, "call", "=.", 0) \
OP(5, CALLC, "callc", "=u.", 0) \
OP(6, CASE, "case", "=u", 0) \
OP(7, CONTINUE, "continue", "=", 0) \
OP(8, CONTINUEC, "continuec", "=u", 0) \
OP(9, CUT, "cut", "=", 0) \
OP(10, DEFAULT, "default", "=", 0) \
OP(11, DERIV_RTX, "deriv_rtx", "f=f", "dFdx($1)") \
OP(12, DERIV_RTY, "deriv_rty", "f=f", "dFdy($1)") \
OP(13, DISCARD, "discard", "=u", 0) \
OP(14, DIV, "div", "f=ff", "$1 / $2") \
OP(15, DP2, "dp2", "f=ff", 0) \
OP(16, DP3, "dp3", "f=ff", 0) \
OP(17, DP4, "dp4", "f=ff", 0) \
OP(18, ELSE, "else", "=", 0) \
OP(19, EMIT, "emit", "=", 0) \
OP(20, EMITTHENCUT, "emitThenCut", "=", 0) \
OP(21, ENDIF, "endif", "=", 0) \
OP(22, ENDLOOP, "endloop", "=", 0) \
OP(23, ENDSWITCH, "endswitch", "=", 0) \
OP(24, EQ, "eq", "m=ff", "equal($1, $2)") \
OP(25, EXP, "exp", "f=f", "exp2($1)") \
OP(26, FRC, "frc", "f=f", "fract($1)") \
OP(27, FTOI, "ftoi", "i=f", "ftoi($1)") \
OP(28, FTOU, "ftou", "u=f", "ftou($1)") \
OP(29, GE, "ge", "m=ff", "greaterThanEqual($1, $2)") \
OP(30, IADD, "iadd", "i=ii", "$1 + $2") \
OP(31, IF, "if", "=u", 0) \
OP(32, IEQ, "ieq", "m=ii", "equal($1, $2)") \
OP(33, IGE, "ige", "m=ii", "greaterThanEqual($1, $2)") \
OP(34, ILT, "ilt", "m=ii", "lessThan($1, $2)") \
OP(35, IMAD, "imad", "i=iii", "$1 * $2 + $3") \
OP(36, IMAX, "imax", "i=ii", "max($1, $2)") \
OP(37, IMIN, "imin", "i=ii", "min($1, $2)") \
OP(38, IMUL, "imul", "ii=ii", 0) \
OP(39, INE, "ine", "m=ii", "notEqual($1, $2)") \
OP(40, INEG, "ineg", "i=i", "-$1") \
OP(41, ISHL, "ishl", "i=ii", "$1 << ($2 & 31)") \
OP(42, ISHR, "ishr", "i=ii", "$1 >> ($2 & 31)") \
OP(43, ITOF, "itof", "f=i", "$F($1)") \
OP(44, LABEL, "label", "=.", 0) \
OP(45, LD, "ld", "x=it", 0) \
OP(46, LD_MS, "ldms", "x=iti", 0) \
OP(47, LOG, "log", "f=f", "log2($1)") \
OP(48, LOOP, "loop", "=", 0) \
OP(49, LT, "lt", "m=ff", "lessThan($1, $2)") \
OP(50, MAD, "mad", "f=fff", "fma($1, $2, $3)") \
OP(51, MIN, "min", "f=ff", "min($1, $2)") \
OP(52, MAX, "max", "f=ff", "max($1, $2)") \
OP(53, CUSTOMDATA, "customdata", "=", 0) \
OP(54, MOV, "mov", "b=b", 0) \
OP(55, MOVC, "movc", "b=ubb", 0) \
OP(56, MUL, "mul", "f=ff", "$1 * $2") \
OP(57, NE, "ne", "m=ff", "notEqual($1, $2)") \
OP(58, NOP, "nop", "=", 0) \
OP(59, NOT, "not", "u=u", "~$1") \
OP(60, OR, "or", "u=uu", "$1 | $2") \
OP(61, RESINFO, "resinfo", "x=it", 0) \
OP(62, RET, "ret", "=", 0) \
OP(63, RETC, "retc", "=u", 0) \
OP(64, ROUND_NE, "round_ne", "f=f", "roundEven($1)") \
OP(65, ROUND_NI, "round_ni", "f=f", "floor($1)") \
OP(66, ROUND_PI, "round_pi", "f=f", "ceil($1)") \
OP(67, ROUND_Z, "round_z", "f=f", "trunc($1)") \
OP(68, RSQ, "rsq", "f=f", "inversesqrt($1)") \
OP(69, SAMPLE, "sample", "x=fts", 0) \
OP(70, SAMPLE_C, "sample_c", "f=ftsf", 0) \
OP(71, SAMPLE_C_LZ, "sample_c_lz", "f=ftsf", 0) \
OP(72, SAMPLE_L, "sample_l", "x=ftsf", 0) \
OP(73, SAMPLE_D, "sample_d", "x=ftsff", 0) \
OP(74, SAMPLE_B, "sample_b", "x=ftsf", 0) \
OP(75, SQRT, "sqrt", "f=f", "sqrt($1)") \
OP(76, SWITCH, "switch", "=u", 0) \
OP(77, SINCOS, "sincos", "ff=f", 0) \
OP(78, UDIV, "udiv", "uu=uu", 0) \
OP(79, ULT, "ult", "m=uu", "lessThan($1, $2)") \
OP(80, UGE, "uge", "m=uu", "greaterThanEqual($1, $2)") \
OP(81, UMUL, "umul", "uu=uu", 0) \
OP(82, UMAD, "umad", "u=uuu", "$1 * $2 + $3") \
OP(83, UMAX, "umax", "u=uu", "max($1, $2)") \
OP(84, UMIN, "umin", "u=uu", "min($1, $2)") \
OP(85, USHR, "ushr", "u=uu", "$1 >> ($2 & 31u)") \
OP(86, UTOF, "utof", "f=u", "$F($1)") \
OP(87, XOR, "xor", "u=uu", "$1 ^ $2") \
OP(88, DCL_RESOURCE, "dcl_resource", "", 0) \
OP(89, DCL_CONSTANT_BUFFER, "dcl_constantbuffer", "", 0) \
OP(90, DCL_SAMPLER, "dcl_sampler", "", 0) \
OP(91, DCL_INDEX_RANGE, "dcl_indexrange", "", 0) \
OP(92, DCL_GS_OUTPUT_PRIMITIVE_TOPOLOGY, "dcl_outputtopology", "", 0) \
OP(93, DCL_GS_INPUT_PRIMITIVE, "dcl_inputprimitive", "", 0) \
OP(94, DCL_MAX_OUTPUT_VERTEX_COUNT, "dcl_maxout", "", 0) \
OP(95, DCL_INPUT, "dcl_input", "", 0) \
OP(96, DCL_INPUT_SGV, "dcl_input_sgv", "", 0) \
OP(97, DCL_INPUT_SIV, "dcl_input_siv", "", 0) \
OP(98, DCL_INPUT_PS, "dcl_input_ps", "", 0) \
OP(99, DCL_INPUT_PS_SGV, "dcl_input_ps_sgv", "", 0) \
OP(100, DCL_INPUT_PS_SIV, "dcl_input_ps_siv", "", 0) \
OP(101, DCL_OUTPUT, "dcl_output", "", 0) \
OP(102, DCL_OUTPUT_SGV, "dcl_output_sgv", "", 0) \
OP(103, DCL_OUTPUT_SIV, "dcl_output_siv", "", 0) \
OP(104, DCL_TEMPS, "dcl_temps", "", 0) \
OP(105, DCL_INDEXABLE_TEMP, "dcl_indexableTemp", "", 0) \
OP(106, DCL_GLOBAL_FLAGS, "dcl_globalFlags", "", 0) \
OP(108, LOD, "lod", "f=fts", 0) \
OP(109, GATHER4, "gather4", "x=fts", 0) \
OP(110, SAMPLE_POS, "samplepos", "f=tu", 0) \
OP(111, SAMPLE_INFO, "sampleinfo", "x=t", 0) \
OP(113, HS_DECLS, "hs_decls", "=", 0) \
OP(114, HS_CONTROL_POINT_PHASE, "hs_control_point_phase", "=", 0) \
OP(115, HS_FORK_PHASE, "hs_fork_phase", "=", 0) \
OP(116, HS_JOIN_PHASE, "hs_join_phase", "=", 0) \
OP(117, EMIT_STREAM, "emit_stream", "=.", 0) \
OP(118, CUT_STREAM, "cut_stream", "=.", 0) \
OP(119, EMITTHENCUT_STREAM, "emitThenCut_stream", "=.", 0) \
OP(120, INTERFACE_CALL, "fcall", "=.", 0) \
OP(121, BUFINFO, "bufinfo", "u=t", 0) \
OP(122, DERIV_RTX_COARSE, "deriv_rtx_coarse", "f=f", "dFdxCoarse($1)") \
OP(123, DERIV_RTX_FINE, "deriv_rtx_fine", "f=f", "dFdxFine($1)") \
OP(124, DERIV_RTY_COARSE, "deriv_rty_coarse", "f=f", "dFdyCoarse($1)") \
OP(125, DERIV_RTY_FINE, "deriv_rty_fine", "f=f", "dFdyFine($1)") \
OP(126, GATHER4_C, "gather4_c", "f=ftsf", 0) \
OP(127, GATHER4_PO, "gather4_po", "x=fits", 0) \
OP(128, GATHER4_PO_C, "gather4_po_c", "f=fitsf", 0) \
OP(129, RCP, "rcp", "f=f", "1.0 / $1") \
OP(130, F32TOF16, "f32tof16", "u=f", 0) \
OP(131, F16TOF32, "f16tof32", "f=u", 0) \
OP(132, UADDC, "uaddc", "uu=uu", 0) \
OP(133, USUBB, "usubb", "uu=uu", 0) \
OP(134, COUNTBITS, "countbits", "i=u", "bitCount($1)") \
OP(135, FIRSTBIT_HI, "firstbit_hi", "u=u", 0) \
OP(136, FIRSTBIT_LO, "firstbit_lo", "i=u", "findLSB($1)") \
OP(137, FIRSTBIT_SHI, "firstbit_shi", "u=i", 0) \
OP(138, UBFE, "ubfe", "u=uuu", 0) \
OP(139, IBFE, "ibfe", "i=iii", 0) \
OP(140, BFI, "bfi", "u=uuuu", 0) \
OP(141, BFREV, "bfrev", "u=u", "bitfieldReverse($1)") \
OP(142, SWAPC, "swapc", "bb=ubb", 0) \
OP(143, DCL_STREAM, "dcl_stream", "", 0) \
OP(144, DCL_FUNCTION_BODY, "dcl_function_body", "", 0) \
OP(145, DCL_FUNCTION_TABLE, "dcl_function_table", "", 0) \
OP(146, DCL_INTERFACE, "dcl_interface", "", 0) \
OP(147, DCL_INPUT_CONTROL_POINT_COUNT, "dcl_input_control_point_count", "", 0) \
OP(148, DCL_OUTPUT_CONTROL_POINT_COUNT, "dcl_output_control_point_count", "", 0) \
OP(149, DCL_TESS_DOMAIN, "dcl_tessellator_domain", "", 0) \
OP(150, DCL_TESS_PARTITIONING, "dcl_tessellator_partitioning", "", 0) \
OP(151, DCL_TESS_OUTPUT_PRIMITIVE, "dcl_tessellator_output_primitive", "", 0) \
OP(152, DCL_HS_MAX_TESSFACTOR, "dcl_hs_max_tessfactor", "", 0) \
OP(153, DCL_HS_FORK_PHASE_INSTANCE_COUNT, "dcl_hs_fork_phase_instance_count", "", 0) \
OP(154, DCL_HS_JOIN_PHASE_INSTANCE_COUNT, "dcl_hs_join_phase_instance_count", "", 0) \
OP(155, DCL_THREAD_GROUP, "dcl_thread_group", "", 0) \
OP(156, DCL_UAV_TYPED, "dcl_uav_typed", "", 0) \
OP(157, DCL_UAV_RAW, "dcl_uav_raw", "", 0) \
OP(158, DCL_UAV_STRUCTURED, "dcl_uav_structured", "", 0) \
OP(159, DCL_TGSM_RAW, "dcl_tgsm_raw", "", 0) \
OP(160, DCL_TGSM_STRUCTURED, "dcl_tgsm_structured", "", 0) \
OP(161, DCL_RESOURCE_RAW, "dcl_resource_raw", "", 0) \
OP(162, DCL_RESOURCE_STRUCTURED, "dcl_resource_structured", "", 0) \
OP(163, LD_UAV_TYPED, "ld_uav_typed", "x=ig", 0) \
OP(164, STORE_UAV_TYPED, "store_uav_typed", "g=ix", 0) \
OP(165, LD_RAW, "ld_raw", "b=ut", 0) \
OP(166, STORE_RAW, "store_raw", "g=ub", 0) \
OP(167, LD_STRUCTURED, "ld_structured", "b=uut", 0) \
OP(168, STORE_STRUCTURED, "store_structured", "g=uub", 0) \
OP(169, ATOMIC_AND, "atomic_and", "g=uu", 0) \
OP(170, ATOMIC_OR, "atomic_or", "g=uu", 0) \
OP(171, ATOMIC_XOR, "atomic_xor", "g=uu", 0) \
OP(172, ATOMIC_CMP_STORE, "atomic_cmp_store", "g=uuu", 0) \
OP(173, ATOMIC_IADD, "atomic_iadd", "g=uu", 0) \
OP(174, ATOMIC_IMAX, "atomic_imax", "g=ui", 0) \
OP(175, ATOMIC_IMIN, "atomic_imin", "g=ui", 0) \
OP(176, ATOMIC_UMAX, "atomic_umax", "g=uu", 0) \
OP(177, ATOMIC_UMIN, "atomic_umin", "g=uu", 0) \
OP(178, IMM_ATOMIC_ALLOC, "imm_atomic_alloc", "ug=", 0) \
OP(179, IMM_ATOMIC_CONSUME, "imm_atomic_consume", "ug=", 0) \
OP(180, IMM_ATOMIC_IADD, "imm_atomic_iadd", "ug=uu", 0) \
OP(181, IMM_ATOMIC_AND, "imm_atomic_and", "ug=uu", 0) \
OP(182, IMM_ATOMIC_OR, "imm_atomic_or", "ug=uu", 0) \
OP(183, IMM_ATOMIC_XOR, "imm_atomic_xor", "ug=uu", 0) \
OP(184, IMM_ATOMIC_EXCH, "imm_atomic_exch", "ug=uu", 0) \
OP(185, IMM_ATOMIC_CMP_EXCH, "imm_atomic_cmp_exch", "ug=uuu", 0) \
OP(186, IMM_ATOMIC_IMAX, "imm_atomic_imax", "ig=ui", 0) \
OP(187, IMM_ATOMIC_IMIN, "imm_atomic_imin", "ig=ui", 0) \
OP(188, IMM_ATOMIC_UMAX, "imm_atomic_umax", "ug=uu", 0) \
OP(189, IMM_ATOMIC_UMIN, "imm_atomic_umin", "ug=uu", 0) \
OP(190, SYNC, "sync", "=", 0) \
OP(191, DADD, "dadd", "d=dd", "$1 + $2") \
OP(192, DMAX, "dmax", "d=dd", "max($1, $2)") \
OP(193, DMIN, "dmin", "d=dd", "min($1, $2)") \
OP(194, DMUL, "dmul", "d=dd", "$1 * $2") \
OP(195, DEQ, "deq", "m=dd", "equal($1, $2)") \
OP(196, DGE, "dge", "m=dd", "greaterThanEqual($1, $2)") \
OP(197, DLT, "dlt", "m=dd", "lessThan($1, $2)") \
OP(198, DNE, "dne", "m=dd", "notEqual($1, $2)") \
OP(199, DMOV, "dmov", "d=d", "$1") \
OP(200, DMOVC, "dmovc", "d=udd", 0) \
OP(201, DTOF, "dtof", "f=d", "$F($1)") \
OP(202, FTOD, "ftod", "d=f", "$D($1)") \
OP(203, EVAL_SNAPPED, "eval_snapped", "f=fi", 0) \
OP(204, EVAL_SAMPLE_INDEX, "eval_sample_index", "f=fi", 0) \
OP(205, EVAL_CENTROID, "eval_centroid", "f=f", 0) \
OP(206, DCL_GS_INSTANCE_COUNT, "dcl_gsinstances", "", 0) \
OP(207, ABORT, "abort", "=", 0) \
OP(208, DEBUG_BREAK, "debug_break", "=", 0) \
OP(210, DDIV, "ddiv", "d=dd", "$1 / $2") \
OP(211, DFMA, "dfma", "d=ddd", "fma($1, $2, $3)") \
OP(212, DRCP, "drcp", "d=d", "1.0lf / $1") \
OP(213, MSAD, "msad", "u=uuu", 0) \
OP(214, DTOI, "dtoi", "i=d", "$I($1)") \
OP(215, DTOU, "dtou", "u=d", "$U($1)") \
OP(216, ITOD, "itod", "d=i", "$D($1)") \
OP(217, UTOD, "utod", "d=u", "$D($1)") \
OP(219, GATHER4_S, "gather4_s", "xu=fts", 0) \
OP(220, GATHER4_C_S, "gather4_c_s", "fu=ftsf", 0) \
OP(221, GATHER4_PO_S, "gather4_po_s", "xu=fits", 0) \
OP(222, GATHER4_PO_C_S, "gather4_po_c_s", "fu=fitsf", 0) \
OP(223, LD_S, "ld_s", "xu=it", 0) \
OP(224, LD_MS_S, "ldms_s", "xu=iti", 0) \
OP(225, LD_UAV_TYPED_S, "ld_uav_typed_s", "xu=ig", 0) \
OP(226, LD_RAW_S, "ld_raw_s", "bu=ut", 0) \
OP(227, LD_STRUCTURED_S, "ld_structured_s", "bu=uut", 0) \
OP(228, SAMPLE_L_S, "sample_l_s", "xu=ftsf", 0) \
OP(229, SAMPLE_C_LZ_S, "sample_c_lz_s", "fu=ftsf", 0) \
OP(230, SAMPLE_CL_S, "sample_cl_s", "xu=ftsf", 0) \
OP(231, SAMPLE_B_CL_S, "sample_b_cl_s", "xu=ftsff", 0) \
OP(232, SAMPLE_D_CL_S, "sample_d_cl_s", "xu=ftsfff", 0) \
OP(233, SAMPLE_C_CL_S, "sample_c_cl_s", "fu=ftsff", 0) \
OP(234, CHECK_ACCESS_FULLY_MAPPED, "check_access_mapped", "u=u", 0)
