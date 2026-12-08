#include "abi.hlsli"
#include "linear.hlsli"

struct Parameters {
    uint word_offset;
    uint word_count;
    uint groups_x;
    uint value;
};
PUSH_CONSTANTS(Parameters, parameters);
RW_BUFFER(0, uint, target);

[numthreads(LINEAR_GROUP_SIZE, 1, 1)] void main(uint3 thread_id : SV_DispatchThreadID) {
    uint index = linear_index(thread_id, parameters.groups_x);
    if (index < parameters.word_count) {
        target[parameters.word_offset + index] = parameters.value;
    }
}
