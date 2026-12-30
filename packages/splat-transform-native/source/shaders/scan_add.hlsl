#include "abi.hlsli"

struct Push {
    uint count;
    uint num_tiles;
    uint groups_x;
    uint write_total;
};
PUSH_CONSTANTS(Push, push);

READ_BUFFER(0, uint, block_offsets);
RW_BUFFER(1, uint, dst_excl);

[numthreads(256, 1, 1)] void main(uint3 group_id : SV_GroupID, uint local_id : SV_GroupIndex) {
    uint tile = group_id.x + group_id.y * push.groups_x;
    if (tile >= push.num_tiles) {
        return;
    }

    uint offset = block_offsets[tile];
    uint tile_base = tile << 10u;
    [unroll] for (uint k = 0u; k < 4u; ++k) {
        uint idx = tile_base + local_id + (k << 8u);
        if (idx < push.count) {
            dst_excl[idx] += offset;
        }
    }
    if (push.write_total != 0u && tile == push.num_tiles - 1u && local_id == 0u) {
        dst_excl[push.count] += offset;
    }
}
