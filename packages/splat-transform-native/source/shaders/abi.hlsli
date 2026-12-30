#pragma once

#ifdef __spirv__
#define PUSH_CONSTANTS(type, name) [[vk::push_constant]] ConstantBuffer<type> name
#define READ_BUFFER(slot, type, name) [[vk::binding(slot, 0)]] StructuredBuffer<type> name
#define RW_BUFFER(slot, type, name) [[vk::binding(slot, 0)]] RWStructuredBuffer<type> name
#define COHERENT_RW_BUFFER(slot, type, name) [[vk::binding(slot, 0)]] globallycoherent RWStructuredBuffer<type> name
#define SPEC_CONST_UINT(id, macro_value, name, default_value) [[vk::constant_id(id)]] const uint name = default_value
#else
#define PUSH_CONSTANTS(type, name) ConstantBuffer<type> name : register(b0, space0)
#define READ_BUFFER(slot, type, name) StructuredBuffer<type> name : register(t##slot, space0)
#define RW_BUFFER(slot, type, name) RWStructuredBuffer<type> name : register(u##slot, space0)
#define COHERENT_RW_BUFFER(slot, type, name) globallycoherent RWStructuredBuffer<type> name : register(u##slot, space0)
#define SPEC_CONST_UINT(id, macro_value, name, default_value) static const uint name = macro_value
#endif
