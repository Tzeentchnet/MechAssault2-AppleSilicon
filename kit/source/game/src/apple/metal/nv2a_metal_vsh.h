#ifndef MA2_NV2A_METAL_VSH_H
#define MA2_NV2A_METAL_VSH_H

#include <cstdint>
#include <string>

extern "C" {
#include "kernel/nv2a_vsh_interp.h"
}

/* Translate an NV2A vertex program to an MSL vertex function named
 * ma2_program_vertex. nv2a_vsh_interp.c is the reference: every operation,
 * output default and edge case (zero-guarded multiplies, rcp(0), log(0))
 * matches it, so the GPU and the CPU interpreter produce the same vertices.
 *
 * The function reads only the attributes the program uses: either packed
 * by the CPU in ascending attribute order, ma2_metal_vsh_inputs() float4s
 * per vertex, or decoded from raw guest vertex arrays; see the source
 * comment for its buffers. Returns false for a program the GPU
 * cannot run: one that writes constants through CXT_WRITE (each vertex would
 * see the previous vertex's writes), or a malformed one. */
uint32_t ma2_metal_vsh_inputs(const Nv2aVshProgram *program);
bool ma2_metal_vsh_source(const Nv2aVshProgram *program, std::string &out);

#endif
