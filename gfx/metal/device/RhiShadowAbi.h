/* RHI-P2/P3: the record the title's RHI command hooks (loader/tools/shtsm_rhi_trace.cpp, RHI thread) hand to the Metal
 * backend (device/RhiShadow.cpp, CP thread) for every indexed draw of a depth-only RHI render pass (and, P3e, of a
 * colour render pass unless APS5_RHI_NATIVE_BASE=0). Plain C layout, shared by both sides. */
#ifndef APS5_RHI_SHADOW_ABI_H
#define APS5_RHI_SHADOW_ABI_H
#include <stdint.h>

#define APS5_RHI_SHADOW_ABI 4
#define APS5_RHI_MAX_STREAMS 8
#define APS5_RHI_MAX_UBS 20  /* FAgcCommandContext VS uniform-buffer table: ctx+0x780, 20 TRefCountPtr slots */
#define APS5_RHI_MAX_SRVS 32 /* VS SRV slots tracked from SetShaderResourceViewParameter */

typedef struct Aps5RhiStream {
    uint64_t va;       /* V# base (guest VA) */
    uint32_t stride;   /* V# stride */
    uint32_t records;  /* V# num_records */
} Aps5RhiStream;

typedef struct Aps5RhiDraw {
    uint32_t abi;            /* APS5_RHI_SHADOW_ABI */
    uint32_t indexed;
    uint64_t vsCode, psCode; /* Agc::Shader::code of the PSO's VS / PS (0: none) */
    uint64_t indexAddress;   /* ib VA + startIndex * index size (the guest index range the draw reads) */
    uint32_t indexCount;     /* from NumPrimitives and the RHI primitive type */
    uint32_t index32;
    int32_t baseVertex;
    uint32_t firstInstance, numInstances;
    uint32_t prim;           /* UE EPrimitiveType (ctx+0xe00) */
    uint32_t nStreams;
    uint32_t depthClear;     /* the RHI render pass clears depth (FRHIRenderPassInfo depth action) */
    uint32_t passFirst;      /* first draw of its RHI render pass */
    uint32_t passLast;       /* last draw of its RHI render pass (submitted at EndRenderPass) */
    uint32_t inQuery;        /* inside a Begin/EndRenderQuery bracket */
    uint64_t passSeq;        /* RHI render pass sequence number */
    Aps5RhiStream streams[APS5_RHI_MAX_STREAMS];
    uint64_t frame;          /* RHI EndFrame count at capture */
    uint64_t captureNs;      /* RHI-side record build time */
    /* ---- v2 (P3): what the native binder sources the VS binding from ---- */
    uint64_t pso;            /* RHI graphics PSO (ctx+0xdf8) */
    uint64_t stateEpoch;     /* v3: hash of the fixed-function state VALUES (SetViewport / SetScissorRect / SetStencilRef /
                              * SetDepthBounds payloads, each with a set-in-this-pass bit), stable across frames */
    uint32_t ubMask;         /* bit i: ub[i] valid (VS uniform buffer i bound in the context) */
    uint32_t srvMask;        /* bit j: srv[j] valid (VS SRV j bound) */
    uint32_t ub[APS5_RHI_MAX_UBS][4];   /* the UB's V# (FAgcUniformBuffer +0x24) */
    uint32_t srv[APS5_RHI_MAX_SRVS][4]; /* the view's descriptor (view +0x48) */
    /* ---- v3 (P3d): a pass identity that is stable across frames ---- */
    uint64_t passSig;        /* FRHIRenderPassInfo: colour/depth RT objects, slices, mips, actions, depth access */
    /* ---- v4 (P3e): colour passes and the pixel stage's RHI sources ---- */
    uint32_t colorTargets;   /* colour render targets of the RHI pass (0: depth-only) */
    uint32_t psUbMask;       /* bit i: psUb[i] valid (PS uniform buffer i: ctx+0x780 + 3 * 0xa0, the SF_Pixel table; P3g) */
    uint32_t psSrvMask;      /* bit j: psSrv[j] valid (PS SRV j, SetShaderResourceViewParameter) */
    uint32_t reserved4;
    uint32_t psUb[APS5_RHI_MAX_UBS][4];
    uint32_t psSrv[APS5_RHI_MAX_SRVS][4];
} Aps5RhiDraw;

#ifdef __cplusplus
extern "C" {
#endif
/* Defined by the Metal backend (weak reference on the loader side: an older backend leaves it null). */
void aps5_rhi_shadow_submit(const Aps5RhiDraw* draw);
/* The record mode the backend wants: 0 none, 1 records for the shadow / native paths (APS5_RHI_SHADOW>=2 or
 * APS5_RHI_NATIVE set). */
int aps5_rhi_shadow_wanted(void);
#ifdef __cplusplus
}
#endif
#endif
