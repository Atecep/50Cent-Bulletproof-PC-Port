#pragma once

#include "gpu/shaders.h"
#include "gpu/vertex.h"

namespace gpu {

struct PsoVertexInput {
    uint32_t regs;
    uint32_t elements[16];
    uint32_t bindings;
    uint32_t strides[16];
};

inline PsoVertexInput PipelineVertexInput(const Assembled& draw) {
    PsoVertexInput key{};
    key.regs = draw.regs;
    for (uint32_t r = 0; r < 16; ++r) {
        if (!(draw.regs & (1u << r))) continue;
        const VertexElement& element = draw.elements[r];
        key.elements[r] = element.format | uint32_t(element.buffer) << 8 | uint32_t(element.offset) << 16;
        key.bindings |= 1u << element.buffer;
        key.strides[element.buffer] = draw.buffers[element.buffer].stride;
    }
    return key;
}

struct PsoKey {
    uint64_t vs, ps;
    PsoVertexInput input;
    uint32_t topo, strip;
    uint32_t blend, src, dst, op, wmask, zen, zwrite, zfunc, sten, sfunc, smask, swmask, sfail, szfail, spass, cull, ccw, fill;
    int32_t zbias; float zslope; uint32_t rtfmt, dsfmt, sref, logic;
};

inline uint64_t PipelineHash(const PsoKey& key) { return Hash(&key, sizeof(key)); }

}  // namespace gpu
