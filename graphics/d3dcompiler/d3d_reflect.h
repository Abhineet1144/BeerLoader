#ifndef BEER_D3D_REFLECT_H
#define BEER_D3D_REFLECT_H
#include <stddef.h>
#include <stdint.h>

/* d3dcompiler_47!D3DReflect for DXBC bytecode: returns an ID3D11ShaderReflection or ID3D12ShaderReflection. */
int32_t __attribute__((ms_abi)) beer_d3d_reflect(const void *code, size_t size, const uint8_t *iid, void **out);

/* BEER_D3DREFLECT_COMPARE: a function to hand out instead of the real DLL's D3DReflect at `real`. */
void *beer_d3d_reflect_compare_wrapper(uint64_t real);
/* BEER_D3DREFLECT_COMPARE: also compare a shader BD12 received for a pipeline. */
void beer_d3d_reflect_compare_shader(const void *code, size_t size);

#endif
