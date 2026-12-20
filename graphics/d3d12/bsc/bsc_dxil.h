/* Beer shader compiler (BSC): DXIL program description (container + dx.* metadata). */
#ifndef BEER_BSC_DXIL_H
#define BEER_BSC_DXIL_H

#include "bsc_ir.h"

/* DXIL ShaderKind */
enum { BSC_STAGE_PIXEL = 0, BSC_STAGE_VERTEX = 1, BSC_STAGE_GEOMETRY = 2, BSC_STAGE_HULL = 3, BSC_STAGE_DOMAIN = 4,
       BSC_STAGE_COMPUTE = 5, BSC_STAGE_LIBRARY = 6, BSC_STAGE_RAYGEN = 7, BSC_STAGE_INTERSECTION = 8,
       BSC_STAGE_ANYHIT = 9, BSC_STAGE_CLOSESTHIT = 10, BSC_STAGE_MISS = 11, BSC_STAGE_CALLABLE = 12,
       BSC_STAGE_MESH = 13, BSC_STAGE_AMPLIFICATION = 14 };

/* DXIL resource classes */
enum { BSC_RES_SRV = 0, BSC_RES_UAV = 1, BSC_RES_CBV = 2, BSC_RES_SAMPLER = 3 };
/* DXIL ResourceKind (shape) */
enum { BSC_RK_INVALID = 0, BSC_RK_TEX1D, BSC_RK_TEX2D, BSC_RK_TEX2DMS, BSC_RK_TEX3D, BSC_RK_TEXCUBE, BSC_RK_TEX1DARRAY,
       BSC_RK_TEX2DARRAY, BSC_RK_TEX2DMSARRAY, BSC_RK_TEXCUBEARRAY, BSC_RK_TYPEDBUFFER, BSC_RK_RAWBUFFER,
       BSC_RK_STRUCTUREDBUFFER, BSC_RK_CBUFFER, BSC_RK_SAMPLER, BSC_RK_TBUFFER, BSC_RK_RTACCEL,
       BSC_RK_FEEDBACK2D, BSC_RK_FEEDBACK2DARRAY };
/* DXIL ComponentType */
enum { BSC_CT_INVALID = 0, BSC_CT_I1, BSC_CT_I16, BSC_CT_U16, BSC_CT_I32, BSC_CT_U32, BSC_CT_I64, BSC_CT_U64,
       BSC_CT_F16, BSC_CT_F32, BSC_CT_F64, BSC_CT_SNORMF16, BSC_CT_UNORMF16, BSC_CT_SNORMF32, BSC_CT_UNORMF32,
       BSC_CT_SNORMF64, BSC_CT_UNORMF64 };

typedef struct BscResource {
    uint32_t cls;            /* BSC_RES_* */
    uint32_t id;             /* range id (createHandle) */
    uint32_t space, lower, size;   /* size UINT32_MAX = unbounded */
    uint32_t kind;           /* BSC_RK_* */
    uint32_t comp_type;      /* element component type (typed resources) */
    uint32_t stride;         /* structured buffers */
    uint32_t sample_count;
    uint32_t cb_size;        /* CBV bytes */
    uint32_t sampler_cmp;    /* comparison sampler */
    int has_counter, globally_coherent, rov;
    uint32_t global;         /* value id of the resource global (BSC_NONE if none) */
    const char *name;
} BscResource;

/* DXIL semantic kinds (system values) */
enum { BSC_SV_ARBITRARY = 0, BSC_SV_VERTEXID = 1, BSC_SV_INSTANCEID = 2, BSC_SV_POSITION = 3,
       BSC_SV_RTINDEX = 4, BSC_SV_VPINDEX = 5, BSC_SV_CLIPDIST = 6, BSC_SV_CULLDIST = 7, BSC_SV_OUTPUTCONTROLPOINTID = 8,
       BSC_SV_DOMAINLOCATION = 9, BSC_SV_PRIMITIVEID = 10, BSC_SV_GSINSTANCEID = 11, BSC_SV_SAMPLEINDEX = 12,
       BSC_SV_ISFRONTFACE = 13, BSC_SV_COVERAGE = 14, BSC_SV_INNERCOVERAGE = 15, BSC_SV_TARGET = 16,
       BSC_SV_DEPTH = 17, BSC_SV_DEPTHLE = 18, BSC_SV_DEPTHGE = 19, BSC_SV_STENCILREF = 20,
       BSC_SV_DISPATCHTHREADID = 21, BSC_SV_GROUPID = 22, BSC_SV_GROUPINDEX = 23, BSC_SV_GROUPTHREADID = 24,
       BSC_SV_TESSFACTOR = 25, BSC_SV_INSIDETESSFACTOR = 26, BSC_SV_VIEWID = 27, BSC_SV_BARYCENTRICS = 28,
       BSC_SV_SHADINGRATE = 29, BSC_SV_CULLPRIMITIVE = 30 };
/* interpolation modes */
enum { BSC_INTERP_UNDEFINED = 0, BSC_INTERP_CONSTANT, BSC_INTERP_LINEAR, BSC_INTERP_LINEAR_CENTROID,
       BSC_INTERP_LINEAR_NOPERSPECTIVE, BSC_INTERP_LINEAR_NOPERSPECTIVE_CENTROID, BSC_INTERP_LINEAR_SAMPLE,
       BSC_INTERP_LINEAR_NOPERSPECTIVE_SAMPLE };

typedef struct BscSigElement {
    uint32_t id;
    const char *name;
    uint32_t comp_type, semantic_kind, interp;
    uint32_t rows, cols, start_row, start_col;   /* start_row ~0u: not allocated (system value) */
    uint32_t semantic_index[32];
} BscSigElement;

typedef struct BscSignature {
    BscSigElement *e;
    uint32_t count;
} BscSignature;

typedef struct BscShaderInfo {
    uint32_t stage;                   /* BSC_STAGE_* */
    uint32_t sm_major, sm_minor;
    const BscFunction *entry;
    BscSignature inputs, outputs, patch;
    BscResource *res;
    uint32_t res_count;
    uint32_t numthreads[3];
    uint64_t flags;                   /* shader flags */
    int early_depth;                  /* [earlydepthstencil] */
    /* mesh shaders (MSState): max output vertices / primitives, topology (1 line, 2 triangle), payload bytes */
    uint32_t ms_max_vertices, ms_max_primitives, ms_topology, ms_payload;
    int has_ms_state;
    /* geometry (GSState): input primitive, max vertices, stream mask, output topology, instances */
    uint32_t gs_input, gs_max_vertices, gs_stream_mask, gs_topology, gs_instances;
    int has_gs_state;
    /* hull (HSState) / domain (DSState): domain (1 isoline, 2 tri, 3 quad), control points in / out, partitioning
     * (1 integer, 2 pow2, 3 fractional odd, 4 fractional even), output primitive (1 point, 2 line, 3 cw, 4 ccw) */
    uint32_t ts_domain, ts_in_cp, ts_out_cp, ts_partitioning, ts_out_prim;
    int has_ts_state;
    const BscFunction *patch_fn;      /* hull: the patch constant function */
    uint32_t payload_size, attrib_size;   /* ray tracing entry points (RayPayloadSize / RayAttribSize tags) */
} BscShaderInfo;

/* An exported entry point of a DXIL library (lib_6_x): ray generation, miss, hit, intersection, callable. */
typedef struct BscLibEntry {
    const char *name;                 /* the function's (mangled) name */
    char short_name[128];             /* demangled export name ("\01?Name@@..." -> "Name") */
    uint32_t kind;                    /* BSC_STAGE_* */
    const BscFunction *fn;
} BscLibEntry;
/* Lists a library's entry points (at most max); returns how many there are. */
uint32_t bsc_dxil_library_entries(BscModule *m, BscLibEntry *out, uint32_t max);
/* bsc_dxil_describe for one export of a library (matched by mangled or demangled name). */
int bsc_dxil_describe_export(BscModule *m, const char *name, BscShaderInfo *info);

/* Mesh -> pixel linkage (as Beer's dxil-spirv link): the mesh shader's per-vertex user outputs at their signature row,
 * per-primitive ones at row + the end row of all per-vertex rows; read from the OSG1 / PSG1 chunks. */
#define BSC_LINK_MAX 64
typedef struct BscStageLink {
    uint32_t count;
    struct { char name[48]; uint32_t index, location, component; int per_primitive; } e[BSC_LINK_MAX];
} BscStageLink;
int bsc_dxil_mesh_link(const uint8_t *ms, size_t ms_size, BscStageLink *link);

/* Finds the DXIL program in a DXBC container. Returns the bitcode (and its size), 0 if there is none. Fills the
 * shader kind and model from the program header. */
int bsc_dxil_find_program(const uint8_t *container, size_t size, const uint8_t **bitcode, size_t *bitcode_size,
                          uint32_t *stage, uint32_t *sm_major, uint32_t *sm_minor);
/* Reads dx.entryPoints / dx.resources. 0 with m->error set when the module is not a DXIL entry point. */
int bsc_dxil_describe(BscModule *m, uint32_t stage, BscShaderInfo *info);

/* Metadata helpers */
const BscMd *bsc_md(const BscModule *m, uint32_t id);
int bsc_md_int(const BscModule *m, uint32_t id, uint64_t *out);
const char *bsc_md_str(const BscModule *m, uint32_t id);

/* DXIL operation of a call (dx.op.* callee, constant first argument): the opcode, or -1. */
int bsc_dxil_op(const BscModule *m, const BscFunction *f, const BscInst *in);

#endif
