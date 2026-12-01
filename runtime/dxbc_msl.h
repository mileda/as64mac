// DXBC (shader model 4/5 vertex and pixel shaders) -> Metal Shading Language source, for d3d11.m.
#pragma once
#include <stdint.h>

typedef struct {
    uint8_t reg, mask, type;  // type: 1 uint, 2 int, 3 float (signature component type)
    uint32_t index;           // semantic index
    char name[32];            // semantic name, upper case
} DxbcSig;

typedef struct {
    int stage;          // 0 pixel, 1 vertex
    int nin;            // vertex shaders: the inputs, for building the vertex descriptor from an input layout
    DxbcSig in[32];
    uint32_t cb_size[14];  // constants (float4s) each constant buffer slot declares (dcl_constantbuffer), 0: none
} DxbcInfo;

// The MSL for one shader (entry point "main0"), malloc'd; NULL with a reason in err when the bytecode uses
// something not translated yet.
char *dxbc_to_msl(const uint8_t *dxbc, uint32_t len, DxbcInfo *info, char *err, int errlen);
