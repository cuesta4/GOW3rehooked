# Minimal GCN gfx7 (Liverpool) disassembler (copy of tools/local/prompt-eval/gcn.py; branch targets in dwords).
# Opcode numbers follow src/gpu/shaders/gcn_spirv.cpp (VOP3 space: VOPC 0-255, VOP2 256+, VOP3-only 320+, VOP1 384+).
import struct

SOP2 = {0:"s_add_u32",1:"s_sub_u32",2:"s_add_i32",3:"s_sub_i32",4:"s_addc_u32",5:"s_subb_u32",6:"s_min_i32",7:"s_min_u32",
        8:"s_max_i32",9:"s_max_u32",10:"s_cselect_b32",11:"s_cselect_b64",14:"s_and_b32",15:"s_and_b64",16:"s_or_b32",
        17:"s_or_b64",18:"s_xor_b32",19:"s_xor_b64",20:"s_andn2_b32",21:"s_andn2_b64",22:"s_orn2_b32",23:"s_orn2_b64",
        24:"s_nand_b32",25:"s_nand_b64",26:"s_nor_b32",27:"s_nor_b64",28:"s_xnor_b32",29:"s_xnor_b64",30:"s_lshl_b32",
        31:"s_lshl_b64",32:"s_lshr_b32",33:"s_lshr_b64",34:"s_ashr_i32",35:"s_ashr_i64",36:"s_bfm_b32",37:"s_bfm_b64",
        38:"s_mul_i32",39:"s_bfe_u32",40:"s_bfe_i32",41:"s_bfe_u64",42:"s_bfe_i64"}
SOPK = {0:"s_movk_i32",2:"s_cmovk_i32",15:"s_addk_i32",16:"s_mulk_i32",18:"s_getreg_b32",19:"s_setreg_b32"}
SOP1 = {3:"s_mov_b32",4:"s_mov_b64",5:"s_cmov_b32",6:"s_cmov_b64",7:"s_not_b32",8:"s_not_b64",9:"s_wqm_b32",10:"s_wqm_b64",
        11:"s_brev_b32",15:"s_bcnt1_i32_b32",16:"s_bcnt1_i32_b64",19:"s_ff1_i32_b32",21:"s_flbit_i32_b32",32:"s_getpc_b64",
        33:"s_setpc_b64",34:"s_swappc_b64",36:"s_and_saveexec_b64",37:"s_or_saveexec_b64",38:"s_xor_saveexec_b64",
        39:"s_andn2_saveexec_b64",40:"s_orn2_saveexec_b64",41:"s_nand_saveexec_b64",42:"s_nor_saveexec_b64",43:"s_xnor_saveexec_b64"}
SOPC = {i:n for i,n in enumerate(["s_cmp_eq_i32","s_cmp_lg_i32","s_cmp_gt_i32","s_cmp_ge_i32","s_cmp_lt_i32","s_cmp_le_i32",
        "s_cmp_eq_u32","s_cmp_lg_u32","s_cmp_gt_u32","s_cmp_ge_u32","s_cmp_lt_u32","s_cmp_le_u32","s_bitcmp0_b32","s_bitcmp1_b32"])}
SOPP = {0:"s_nop",1:"s_endpgm",2:"s_branch",4:"s_cbranch_scc0",5:"s_cbranch_scc1",6:"s_cbranch_vccz",7:"s_cbranch_vccnz",
        8:"s_cbranch_execz",9:"s_cbranch_execnz",10:"s_barrier",12:"s_waitcnt",13:"s_sethalt",14:"s_sleep",15:"s_setprio",
        16:"s_sendmsg",19:"s_trap",20:"s_icache_inv",21:"s_incperflevel",22:"s_decperflevel",23:"s_ttracedata"}
SMRD = {0:"s_load_dword",1:"s_load_dwordx2",2:"s_load_dwordx4",3:"s_load_dwordx8",4:"s_load_dwordx16",8:"s_buffer_load_dword",
        9:"s_buffer_load_dwordx2",10:"s_buffer_load_dwordx4",11:"s_buffer_load_dwordx8",12:"s_buffer_load_dwordx16",30:"s_memtime",31:"s_dcache_inv"}
VOP2 = ["v_cndmask_b32","v_readlane_b32","v_writelane_b32","v_add_f32","v_sub_f32","v_subrev_f32","v_mac_legacy_f32",
        "v_mul_legacy_f32","v_mul_f32","v_mul_i32_i24","v_mul_hi_i32_i24","v_mul_u32_u24","v_mul_hi_u32_u24","v_min_legacy_f32",
        "v_max_legacy_f32","v_min_f32","v_max_f32","v_min_i32","v_max_i32","v_min_u32","v_max_u32","v_lshr_b32","v_lshrrev_b32",
        "v_ashr_i32","v_ashrrev_i32","v_lshl_b32","v_lshlrev_b32","v_and_b32","v_or_b32","v_xor_b32","v_bfm_b32","v_mac_f32",
        "v_madmk_f32","v_madak_f32","v_bcnt_u32_b32","v_mbcnt_lo_u32_b32","v_mbcnt_hi_u32_b32","v_add_i32","v_sub_i32",
        "v_subrev_i32","v_addc_u32","v_subb_u32","v_subbrev_u32","v_ldexp_f32","v_cvt_pkaccum_u8_f32","v_cvt_pknorm_i16_f32",
        "v_cvt_pknorm_u16_f32","v_cvt_pkrtz_f16_f32","v_cvt_pk_u16_u32","v_cvt_pk_i16_i32"]
VOP1 = {0:"v_nop",1:"v_mov_b32",2:"v_readfirstlane_b32",5:"v_cvt_f32_i32",6:"v_cvt_f32_u32",7:"v_cvt_u32_f32",8:"v_cvt_i32_f32",
        10:"v_cvt_f16_f32",11:"v_cvt_f32_f16",12:"v_cvt_rpi_i32_f32",13:"v_cvt_flr_i32_f32",17:"v_cvt_f32_ubyte0",18:"v_cvt_f32_ubyte1",
        19:"v_cvt_f32_ubyte2",20:"v_cvt_f32_ubyte3",32:"v_fract_f32",33:"v_trunc_f32",34:"v_ceil_f32",35:"v_rndne_f32",36:"v_floor_f32",
        37:"v_exp_f32",38:"v_log_clamp_f32",39:"v_log_f32",40:"v_rcp_clamp_f32",41:"v_rcp_legacy_f32",42:"v_rcp_f32",43:"v_rcp_iflag_f32",
        44:"v_rsq_clamp_f32",45:"v_rsq_legacy_f32",46:"v_rsq_f32",51:"v_sqrt_f32",53:"v_sin_f32",54:"v_cos_f32",55:"v_not_b32",
        56:"v_bfrev_b32",57:"v_ffbh_u32",58:"v_ffbl_b32",59:"v_ffbh_i32",63:"v_frexp_exp_i32_f32",64:"v_frexp_mant_f32",66:"v_movreld_b32",
        67:"v_movrels_b32",68:"v_movrelsd_b32"}
VOP3 = {320:"v_mad_legacy_f32",321:"v_mad_f32",322:"v_mad_i32_i24",323:"v_mad_u32_u24",324:"v_cubeid_f32",325:"v_cubesc_f32",
        326:"v_cubetc_f32",327:"v_cubema_f32",328:"v_bfe_u32",329:"v_bfe_i32",330:"v_bfi_b32",331:"v_fma_f32",333:"v_lerp_u8",
        334:"v_alignbit_b32",335:"v_alignbyte_b32",337:"v_min3_f32",338:"v_min3_i32",339:"v_min3_u32",340:"v_max3_f32",
        341:"v_max3_i32",342:"v_max3_u32",343:"v_med3_f32",344:"v_med3_i32",345:"v_med3_u32",350:"v_cvt_pk_u8_f32",
        351:"v_div_fixup_f32",361:"v_mul_lo_u32",362:"v_mul_hi_u32",363:"v_mul_lo_i32",364:"v_mul_hi_i32",365:"v_div_scale_f32",
        367:"v_div_fmas_f32"}
CMP = ["f","lt","eq","le","gt","lg","ge","o","u","nge","nlg","ngt","nle","neq","nlt","tru"]
ICMP = ["f","lt","eq","le","gt","ne","ge","t"]
def vopc(op):
    g, c = op & 0xF0, op & 0xF
    t = {0x00:"v_cmp_%s_f32",0x10:"v_cmpx_%s_f32",0x40:"v_cmps_%s_f32",0x50:"v_cmpsx_%s_f32",0x80:"v_cmp_%s_i32",0x90:"v_cmpx_%s_i32",
         0xC0:"v_cmp_%s_u32",0xD0:"v_cmpx_%s_u32"}.get(g)
    if op in (0x88, 0x98): return "v_cmp%s_class_f32" % ("x" if op == 0x98 else "")
    if not t: return f"vopc_{op:#x}"
    return t % (CMP[c] if g in (0, 0x10, 0x40, 0x50) else ICMP[c & 7])
MIMG = {0:"image_load",1:"image_load_mip",8:"image_store",14:"image_get_resinfo",32:"image_sample",33:"image_sample_cl",
        34:"image_sample_d",36:"image_sample_l",37:"image_sample_b",39:"image_sample_lz",40:"image_sample_c",44:"image_sample_c_l",
        45:"image_sample_c_b",47:"image_sample_c_lz",48:"image_sample_o",55:"image_sample_lz_o",56:"image_sample_c_o",64:"image_gather4",
        96:"image_get_lod"}
MUBUF = {0:"buffer_load_format_x",1:"buffer_load_format_xy",2:"buffer_load_format_xyz",3:"buffer_load_format_xyzw",
         12:"buffer_load_dword",13:"buffer_load_dwordx2",14:"buffer_load_dwordx4",15:"buffer_load_dwordx3",28:"buffer_store_dword"}
MTBUF = {0:"tbuffer_load_format_x",1:"tbuffer_load_format_xy",2:"tbuffer_load_format_xyz",3:"tbuffer_load_format_xyzw"}
INLINE_F = {240:0.5,241:-0.5,242:1.0,243:-1.0,244:2.0,245:-2.0,246:4.0,247:-4.0}

def f32(u): return struct.unpack("<f", struct.pack("<I", u))[0]
def sreg(n):
    if n <= 103: return f"s{n}"
    return {106:"vcc_lo",107:"vcc_hi",124:"m0",126:"exec_lo",127:"exec_hi",251:"vccz",252:"execz",253:"scc"}.get(n, f"?{n}")
def src(n, lit=None):
    if n >= 256: return f"v{n-256}"
    if n == 128: return "0"
    if 129 <= n <= 192: return str(n - 128)
    if 193 <= n <= 208: return str(192 - n)
    if n in INLINE_F: return repr(INLINE_F[n])
    if n == 255: return f"{f32(lit):.6g}/{lit:#x}"
    return sreg(n)

def disasm(code):
    out, pc, w = [], 0, lambda p: struct.unpack_from("<I", code, p)[0]
    while pc + 4 <= len(code):
        a = w(pc); n = 4; lit = w(pc + 4) if pc + 8 <= len(code) else 0; txt = None; uses_lit = False
        if a >> 23 == 0b101111111:                                  # SOPP
            op = (a >> 16) & 0x7F; imm = a & 0xFFFF
            txt = f"{SOPP.get(op, f'sopp_{op}')} {imm:#x}" if op not in (1,) else "s_endpgm"
            if op in (2,4,5,6,7,8,9): txt = f"{SOPP[op]} -> {(pc + 4) // 4 + ((imm ^ 0x8000) - 0x8000)}"  # dword pc
        elif a >> 23 == 0b101111110:                                # SOPC
            op = (a >> 16) & 0x7F; s0, s1 = a & 0xFF, (a >> 8) & 0xFF
            uses_lit = 255 in (s0, s1); txt = f"{SOPC.get(op, f'sopc_{op}')} {src(s0, lit)}, {src(s1, lit)}"
        elif a >> 23 == 0b101111101:                                # SOP1
            op = (a >> 8) & 0xFF; s0, d = a & 0xFF, (a >> 16) & 0x7F
            uses_lit = s0 == 255; txt = f"{SOP1.get(op, f'sop1_{op}')} {sreg(d)}, {src(s0, lit)}"
        elif a >> 28 == 0b1011:                                     # SOPK
            op = (a >> 23) & 0x1F; txt = f"{SOPK.get(op, f'sopk_{op}')} {sreg((a >> 16) & 0x7F)}, {a & 0xFFFF:#x}"
        elif a >> 30 == 0b10:                                       # SOP2
            op = (a >> 23) & 0x7F; s0, s1, d = a & 0xFF, (a >> 8) & 0xFF, (a >> 16) & 0x7F
            uses_lit = 255 in (s0, s1); txt = f"{SOP2.get(op, f'sop2_{op}')} {sreg(d)}, {src(s0, lit)}, {src(s1, lit)}"
        elif a >> 27 == 0b11000:                                    # SMRD
            op = (a >> 22) & 0x1F; d, base, imm, off = (a >> 15) & 0x7F, ((a >> 9) & 0x3F) * 2, (a >> 8) & 1, a & 0xFF
            o = f"{off*4:#x}" if imm else (f"lit {lit*4:#x}" if off == 255 else sreg(off))
            uses_lit = not imm and off == 255
            cnt = [1,2,4,8,16][op & 7] if (op & 7) < 5 else 1
            txt = f"{SMRD.get(op, f'smrd_{op}')} s[{d}:{d+cnt-1}], s[{base}:{base+(3 if op >= 8 else 1)}], {o}"
        elif a >> 25 == 0b0111111:                                  # VOP1
            op = (a >> 9) & 0xFF; s0 = a & 0x1FF; uses_lit = s0 == 255
            txt = f"{VOP1.get(op, f'vop1_{op}')} v{(a >> 17) & 0xFF}, {src(s0, lit)}"
        elif a >> 25 == 0b0111110:                                  # VOPC
            op = (a >> 17) & 0xFF; s0 = a & 0x1FF; uses_lit = s0 == 255
            txt = f"{vopc(op)} vcc, {src(s0, lit)}, v{(a >> 9) & 0xFF}"
        elif a >> 31 == 0:                                          # VOP2
            op = (a >> 25) & 0x3F; s0 = a & 0x1FF; v1 = (a >> 9) & 0xFF; d = (a >> 17) & 0xFF
            name = VOP2[op] if op < len(VOP2) else f"vop2_{op}"
            if op in (32, 33):
                k = f"{f32(lit):.6g}/{lit:#x}"; n = 8
                txt = f"{name} v{d}, {src(s0)}, {k}, v{v1}" if op == 32 else f"{name} v{d}, {src(s0)}, v{v1}, {k}"
            else:
                uses_lit = s0 == 255
                txt = f"{name} v{d}, {src(s0, lit)}, v{v1}" + (", vcc" if op in (0, 40, 41, 42) else "")
        elif a >> 26 == 0b110100:                                   # VOP3
            b = w(pc + 4); n = 8; lit = w(pc + 8) if pc + 12 <= len(code) else 0
            op = (a >> 17) & 0x1FF; d = a & 0xFF; absm = (a >> 8) & 7; clamp = (a >> 11) & 1
            s = [b & 0x1FF, (b >> 9) & 0x1FF, (b >> 18) & 0x1FF]; omod = (b >> 27) & 3; neg = (b >> 29) & 7
            def m(i):
                t = src(s[i], lit)
                if absm >> i & 1: t = f"|{t}|"
                if neg >> i & 1: t = f"-{t}"
                return t
            if op < 256:
                name, args = vopc(op), [sreg(d), m(0), m(1)]
            elif op < 320:
                name = VOP2[op - 256] if op - 256 < len(VOP2) else f"vop2_{op-256}"
                args = [f"v{d}", m(0), m(1)] + ([sreg(s[2])] if op == 256 else [])
            elif op < 384:
                name = VOP3.get(op, f"vop3_{op}"); args = [f"v{d}", m(0), m(1), m(2)]
                if op in (365,): args = [f"v{d}", f"vcc?", m(0), m(1), m(2)]
            else:
                name = VOP1.get(op - 384, f"vop1_{op-384}"); args = [f"v{d}", m(0)]
            uses_lit = 255 in s
            txt = f"{name} {', '.join(args)}" + (" clamp" if clamp else "") + ({1:" mul:2",2:" mul:4",3:" div:2"}.get(omod, ""))
            if uses_lit: n = 12; uses_lit = False
        elif a >> 26 == 0b110010:                                   # VINTRP
            op = (a >> 16) & 3; txt = f"{['v_interp_p1_f32','v_interp_p2_f32','v_interp_mov_f32'][op]} v{(a >> 18) & 0xFF}, " \
                  f"{('v%d' % (a & 0xFF)) if op < 2 else ['p10','p20','p0'][a & 3]}, attr{(a >> 10) & 0x3F}.{'xyzw'[(a >> 8) & 3]}"
        elif a >> 26 == 0b111100:                                   # MIMG
            b = w(pc + 4); n = 8; op = (a >> 18) & 0x7F; dmask = (a >> 8) & 0xF
            txt = f"{MIMG.get(op, f'mimg_{op}')} v[{(b >> 8) & 0xFF}..], v{b & 0xFF}.., T#s[{((b >> 16) & 0x1F)*4}], S#s[{((b >> 21) & 0x1F)*4}] dmask:{dmask:#x}"
        elif a >> 26 == 0b111010:                                   # MTBUF
            b = w(pc + 4); n = 8; op = (a >> 16) & 7
            txt = f"{MTBUF.get(op, f'mtbuf_{op}')} v[{(b >> 8) & 0xFF}..], v{b & 0xFF}, V#s[{((b >> 16) & 0x1F)*4}] off:{a & 0xFFF:#x} soff:{src(b >> 24)} idxen:{a >> 13 & 1} offen:{a >> 12 & 1} dfmt:{a >> 19 & 15} nfmt:{a >> 23 & 7}"
        elif a >> 26 == 0b111000:                                   # MUBUF
            b = w(pc + 4); n = 8; op = (a >> 18) & 0x7F
            txt = f"{MUBUF.get(op, f'mubuf_{op}')} v[{(b >> 8) & 0xFF}..], v{b & 0xFF}, V#s[{((b >> 16) & 0x1F)*4}] off:{a & 0xFFF:#x} soff:{src(b >> 24)} idxen:{a >> 13 & 1} offen:{a >> 12 & 1}"
        elif a >> 26 == 0b111110:                                   # EXP
            b = w(pc + 4); n = 8; tgt = (a >> 4) & 0x3F
            tn = f"mrt{tgt}" if tgt < 8 else "mrtz" if tgt == 8 else "null" if tgt == 9 else f"pos{tgt-12}" if 12 <= tgt < 16 else f"param{tgt-32}" if tgt >= 32 else f"tgt{tgt}"
            vs = [f"v{(b >> (8*i)) & 0xFF}" if (a >> i) & 1 else "off" for i in range(4)]
            txt = f"exp {tn} {' '.join(vs)}" + (" compr" if a >> 10 & 1 else "") + (" done" if a >> 11 & 1 else "") + (" vm" if a >> 12 & 1 else "")
        elif a >> 26 == 0b110110:
            n = 8; txt = f"ds_op{(a >> 18) & 0xFF}"
        else:
            txt = f".word {a:#010x}"
        if uses_lit: n += 4
        out.append((pc, txt))
        if txt == "s_endpgm": break
        pc += n
    return out
