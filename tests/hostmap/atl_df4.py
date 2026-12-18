#!/usr/bin/env python3
"""atl_df4.py: a line-by-line Python port of the Linux kernel's AMD address translation library (drivers/ras/amd/atl,
Linux v6.12: core.c norm_to_sys_addr, denormalize.c, dehash.c, internal.h) for the Data Fabric 4 interleave modes of
ONE socket, used to check the host memory map amd_df4 (pimid_host_map.h) in reverse: a memory controller's normalised
address goes back to the system address. The kernel is GPL-2.0-or-later; this port is test code only.

Scope of the port (the kernel functions, same names and order): expand_bits, remove_bits; denormalize_address ->
denorm_addr_common (make_space_for_coh_st_id_split_2_1, get_coh_st_id_df4, insert_coh_st_id_split_2_1) for
DF4_NPS4_2CHAN_HASH / DF4_NPS2_4CHAN_HASH / DF4_NPS1_8CHAN_HASH, denorm_addr_df4_np2 for DF4_NPS4_3CHAN_HASH /
DF4_NPS2_6CHAN_HASH / DF4_NPS1_12CHAN_HASH / DF4_NPS2_5CHAN_HASH / DF4_NPS1_10CHAN_HASH; then dehash_address ->
df4_dehash_addr. Fixed context: one socket, one die, no base address or hole, COH_ST remapping off (the logical
COH_ST Fabric ID is the physical one), destination Fabric ID 0, interleave bit 8. The DF4 control register's hash
enables are booleans here (FIELD_GET of DF4_HASH_CTL_64K / _2M / _1G)."""

M64 = (1 << 64) - 1
def GENMASK_ULL(h, l): return ((M64 >> (63 - h)) & ~((1 << l) - 1)) & M64
def BIT_ULL(n): return 1 << n
def FIELD_GET_BIT(n, v): return (v >> n) & 1

NONE = 0
DF4_NPS4_2CHAN_HASH, DF4_NPS2_4CHAN_HASH, DF4_NPS1_8CHAN_HASH = 0x10, 0x11, 0x12
DF4_NPS4_3CHAN_HASH, DF4_NPS2_6CHAN_HASH, DF4_NPS1_12CHAN_HASH = 0x13, 0x14, 0x15
DF4_NPS2_5CHAN_HASH, DF4_NPS1_10CHAN_HASH = 0x16, 0x17
MODE_OF_CHANNELS = {1: NONE, 2: DF4_NPS4_2CHAN_HASH, 4: DF4_NPS2_4CHAN_HASH, 8: DF4_NPS1_8CHAN_HASH,
                    3: DF4_NPS4_3CHAN_HASH, 6: DF4_NPS2_6CHAN_HASH, 12: DF4_NPS1_12CHAN_HASH,
                    5: DF4_NPS2_5CHAN_HASH, 10: DF4_NPS1_10CHAN_HASH}

class Map:
    def __init__(self, nchan, h64k=True, h2m=True, h1g=True):
        self.intlv_mode = MODE_OF_CHANNELS[nchan]
        self.intlv_bit_pos = 8
        self.num_intlv_chan = nchan
        self.total_intlv_chan = nchan          # one socket
        self.total_intlv_bits = (nchan - 1).bit_length() if nchan & (nchan - 1) == 0 else 0
        self.num_intlv_sockets = 1
        self.hash_ctl_64k, self.hash_ctl_2M, self.hash_ctl_1G = int(h64k), int(h2m), int(h1g)

class Ctx:
    def __init__(self, m, coh_st_fabric_id, norm_addr):
        self.map = m; self.coh_st_fabric_id = coh_st_fabric_id; self.ret_addr = norm_addr

component_id_mask = 0xFF
def get_dst_fabric_id(ctx): return 0                  # DF4_DST_FABRIC_ID of the map: the first COH_ST, 0

# internal.h
def expand_bits(bit_num, num_bits, data):
    if not num_bits: return data
    if not bit_num: return (data << num_bits) & M64
    temp1 = data & GENMASK_ULL(bit_num - 1, 0)
    temp2 = data & GENMASK_ULL(63, bit_num)
    temp2 = (temp2 << num_bits) & M64
    return temp1 | temp2

def remove_bits(low_bit, high_bit, data):
    if not low_bit: return data >> high_bit
    temp1 = GENMASK_ULL(low_bit - 1, 0) & data
    temp2 = GENMASK_ULL(63, high_bit + 1) & data
    temp2 >>= high_bit - low_bit + 1
    return temp1 | temp2

# denormalize.c
def make_space_for_coh_st_id_split_2_1(ctx):
    denorm_addr = expand_bits(ctx.map.intlv_bit_pos, 1, ctx.ret_addr)
    if ctx.map.total_intlv_bits <= 1: return denorm_addr
    return expand_bits(12, ctx.map.total_intlv_bits - 1, denorm_addr)

def get_coh_st_id_df4(ctx):
    num_intlv_bits = (ctx.map.num_intlv_chan).bit_length() - 1      # ilog2
    mask = component_id_mask
    coh_st_id = ctx.coh_st_fabric_id & mask
    coh_st_id -= get_dst_fabric_id(ctx) & mask
    mask = GENMASK_ULL(num_intlv_bits - 1, 0) if num_intlv_bits else 0
    coh_st_id &= mask
    if ctx.map.num_intlv_sockets <= 1: return coh_st_id
    raise NotImplementedError('socket interleaving is outside this port')

def insert_coh_st_id_split_2_1(ctx, denorm_addr, coh_st_id):
    denorm_addr |= (coh_st_id & BIT_ULL(0)) << ctx.map.intlv_bit_pos
    denorm_addr |= (coh_st_id & GENMASK_ULL(2, 1)) << 11
    return denorm_addr

def denorm_addr_common(ctx):
    # get_logical_coh_st_fabric_id: remapping off -> the physical ID
    denorm_addr = make_space_for_coh_st_id_split_2_1(ctx)
    coh_st_id = get_coh_st_id_df4(ctx)
    ctx.ret_addr = insert_coh_st_id_split_2_1(ctx, denorm_addr, coh_st_id)
    return 0

def denorm_addr_df4_np2(ctx):
    mode = ctx.map.intlv_mode
    if mode == DF4_NPS4_3CHAN_HASH: mod_value, shift_value = 3, 13
    elif mode == DF4_NPS2_6CHAN_HASH: mod_value, shift_value = 3, 12
    elif mode == DF4_NPS1_12CHAN_HASH: mod_value, shift_value = 3, 11
    elif mode == DF4_NPS2_5CHAN_HASH: mod_value, shift_value = 5, 13
    elif mode == DF4_NPS1_10CHAN_HASH: mod_value, shift_value = 5, 12
    else: return -1
    if ctx.map.num_intlv_sockets == 1:
        hash_pa8 = 1 if (BIT_ULL(shift_value) & ctx.ret_addr) else 0
        temp_addr_a = remove_bits(shift_value, shift_value, ctx.ret_addr)
    else:
        raise NotImplementedError('socket interleaving is outside this port')
    temp_addr_a = expand_bits(8, 1, temp_addr_a)
    if mode in (DF4_NPS2_6CHAN_HASH, DF4_NPS1_10CHAN_HASH):
        temp_addr_a = expand_bits(13, 1, temp_addr_a)
    elif mode == DF4_NPS1_12CHAN_HASH:
        temp_addr_a = expand_bits(12, 2, temp_addr_a)
    temp_addr_a &= GENMASK_ULL(13, 0)
    shift_value += 1 - ((ctx.map.num_intlv_sockets).bit_length() - 1)
    temp_addr_b = GENMASK_ULL(63, shift_value) & ctx.ret_addr
    temp_addr_b >>= shift_value
    temp_addr_b *= mod_value
    mask = component_id_mask
    log_coh_st_offset = (ctx.coh_st_fabric_id & mask) - (get_dst_fabric_id(ctx) & mask)
    group = log_coh_st_offset // mod_value
    group_offset = log_coh_st_offset % mod_value
    if hash_pa8:
        if not group_offset: group_offset = mod_value - 1
        else: group_offset -= 1
    temp_addr_b += group_offset
    temp_addr_b <<= 14
    ctx.ret_addr = (temp_addr_a | temp_addr_b) & M64
    h64, h2, h1 = ctx.map.hash_ctl_64k, ctx.map.hash_ctl_2M, ctx.map.hash_ctl_1G
    hashed_bit = 1 if hash_pa8 else 0
    hashed_bit ^= FIELD_GET_BIT(14, ctx.ret_addr)
    hashed_bit ^= FIELD_GET_BIT(16, ctx.ret_addr) & h64
    hashed_bit ^= FIELD_GET_BIT(21, ctx.ret_addr) & h2
    hashed_bit ^= FIELD_GET_BIT(30, ctx.ret_addr) & h1
    ctx.ret_addr |= hashed_bit << 8
    if mode in (DF4_NPS4_3CHAN_HASH, DF4_NPS2_5CHAN_HASH): return 0
    if mode == DF4_NPS1_12CHAN_HASH: hashed_bit = 1 if (group & 2) else 0
    else: hashed_bit = group & 1
    hashed_bit ^= FIELD_GET_BIT(18, ctx.ret_addr) & h64
    hashed_bit ^= FIELD_GET_BIT(23, ctx.ret_addr) & h2
    hashed_bit ^= FIELD_GET_BIT(32, ctx.ret_addr) & h1
    ctx.ret_addr |= hashed_bit << 13
    if mode != DF4_NPS1_12CHAN_HASH: return 0
    hashed_bit = group & 1
    hashed_bit ^= FIELD_GET_BIT(17, ctx.ret_addr) & h64
    hashed_bit ^= FIELD_GET_BIT(22, ctx.ret_addr) & h2
    hashed_bit ^= FIELD_GET_BIT(31, ctx.ret_addr) & h1
    ctx.ret_addr |= hashed_bit << 12
    return 0

def denormalize_address(ctx):
    mode = ctx.map.intlv_mode
    if mode == NONE: return 0
    if mode in (DF4_NPS4_3CHAN_HASH, DF4_NPS2_6CHAN_HASH, DF4_NPS1_12CHAN_HASH, DF4_NPS2_5CHAN_HASH, DF4_NPS1_10CHAN_HASH):
        return denorm_addr_df4_np2(ctx)
    return denorm_addr_common(ctx)

# dehash.c
def df4_dehash_addr(ctx):
    h64, h2, h1 = ctx.map.hash_ctl_64k, ctx.map.hash_ctl_2M, ctx.map.hash_ctl_1G
    intlv_bit = FIELD_GET_BIT(8, ctx.ret_addr)
    hashed_bit = intlv_bit
    hashed_bit ^= FIELD_GET_BIT(16, ctx.ret_addr) & h64
    hashed_bit ^= FIELD_GET_BIT(21, ctx.ret_addr) & h2
    hashed_bit ^= FIELD_GET_BIT(30, ctx.ret_addr) & h1
    if ctx.map.num_intlv_sockets == 1:
        hashed_bit ^= FIELD_GET_BIT(14, ctx.ret_addr)
    if hashed_bit != intlv_bit: ctx.ret_addr ^= BIT_ULL(8)
    if ctx.map.total_intlv_chan <= 2: return 0
    intlv_bit = FIELD_GET_BIT(12, ctx.ret_addr)
    hashed_bit = intlv_bit
    hashed_bit ^= FIELD_GET_BIT(17, ctx.ret_addr) & h64
    hashed_bit ^= FIELD_GET_BIT(22, ctx.ret_addr) & h2
    hashed_bit ^= FIELD_GET_BIT(31, ctx.ret_addr) & h1
    if hashed_bit != intlv_bit: ctx.ret_addr ^= BIT_ULL(12)
    if ctx.map.total_intlv_chan <= 4: return 0
    intlv_bit = FIELD_GET_BIT(13, ctx.ret_addr)
    hashed_bit = intlv_bit
    hashed_bit ^= FIELD_GET_BIT(18, ctx.ret_addr) & h64
    hashed_bit ^= FIELD_GET_BIT(23, ctx.ret_addr) & h2
    hashed_bit ^= FIELD_GET_BIT(32, ctx.ret_addr) & h1
    if hashed_bit != intlv_bit: ctx.ret_addr ^= BIT_ULL(13)
    if ctx.map.total_intlv_chan <= 8: return 0
    intlv_bit = FIELD_GET_BIT(14, ctx.ret_addr)
    hashed_bit = intlv_bit
    hashed_bit ^= FIELD_GET_BIT(19, ctx.ret_addr) & h64
    hashed_bit ^= FIELD_GET_BIT(24, ctx.ret_addr) & h2
    hashed_bit ^= FIELD_GET_BIT(33, ctx.ret_addr) & h1
    if hashed_bit != intlv_bit: ctx.ret_addr ^= BIT_ULL(14)
    return 0

def dehash_address(ctx):
    mode = ctx.map.intlv_mode
    if mode in (NONE, DF4_NPS4_3CHAN_HASH, DF4_NPS2_5CHAN_HASH, DF4_NPS2_6CHAN_HASH, DF4_NPS1_10CHAN_HASH, DF4_NPS1_12CHAN_HASH):
        return 0
    if mode in (DF4_NPS4_2CHAN_HASH, DF4_NPS2_4CHAN_HASH, DF4_NPS1_8CHAN_HASH):
        return df4_dehash_addr(ctx)
    return -1

# core.c norm_to_sys_addr, for this context (no base address, no hole)
def norm_to_sys_addr(m, coh_st_fabric_id, norm_addr):
    ctx = Ctx(m, coh_st_fabric_id, norm_addr)
    if denormalize_address(ctx): raise ValueError('denormalize_address failed')
    if dehash_address(ctx): raise ValueError('dehash_address failed')
    return ctx.ret_addr
