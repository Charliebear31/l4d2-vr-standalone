/* Vulkan 1.3 on a Vulkan 1.1 device (Quest 2: Adreno 650, device API 1.1.295).
 *
 * The mod's DXVK 2.6.1 needs a 1.3 device: it renders only through dynamic rendering and reads
 * the Vulkan 1.1/1.2/1.3 feature and property structs. The Quest driver has most of that as
 * extensions (see quest2-vk-extensions.txt) but not dynamic rendering. This layer sits in the
 * host dispatch tables (VktDisp) under the generated thunks, so it only sees host structs:
 *  - physical device: reports API 1.3; Vulkan11/12/13 feature + property structs are answered
 *    from the core 1.1 / extension structs; VkFormatProperties3 from VkFormatProperties;
 *  - vkCreateDevice: Vulkan11/12/13Features become the extension feature structs, and those
 *    extensions are enabled;
 *  - dynamic rendering: vkCmdBeginRendering/EndRendering become render passes (cached
 *    VkRenderPass2 + VkFramebuffer per attachment set); pipelines made for dynamic rendering get
 *    a compatible render pass (only formats and sample counts matter for one subpass);
 *  - maintenance4's vkGetDeviceBuffer/ImageMemoryRequirements: through a temporary object.
 * Features the Quest lacks and DXVK requires but the d3d9 path barely uses are reported present:
 * shaderOutputViewportIndex/Layer, shaderZeroInitializeWorkgroupMemory, maintenance4 (see NOTES).
 *
 * On when the device reports < 1.3, or L4D2_VK13_EMU=1 (tests the path on a PC driver). */
#include "vkthunk.h"
#include "vkthunk_disp.h"
#include "host.h"
#include <sys/stat.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <stddef.h>
#include "vr_backend.h"

/* ---------------------------------------------------------------- state */
static VktDisp real_i;                 /* the instance's real functions (copy before patching) */
static int have_inst;
typedef struct { VkPhysicalDevice pd; int emu; uint32_t api; char **ext; uint32_t next; } Pd;
static Pd pds[8]; static unsigned npds;
static pthread_mutex_t elock = PTHREAD_MUTEX_INITIALIZER;

static Pd *pd_of(VkPhysicalDevice pd) {
    pthread_mutex_lock(&elock);
    for (unsigned i = 0; i < npds; i++) if (pds[i].pd == pd) { pthread_mutex_unlock(&elock); return &pds[i]; }
    Pd *p = npds < 8 ? &pds[npds++] : &pds[7];
    memset(p, 0, sizeof *p); p->pd = pd;
    VkPhysicalDeviceProperties pr; real_i.vkGetPhysicalDeviceProperties(pd, &pr);
    p->api = pr.apiVersion;
    const char *f = getenv("L4D2_VK13_EMU");
    p->emu = (f && *f == '1') || (VK_API_VERSION_MAJOR(pr.apiVersion) == 1 && VK_API_VERSION_MINOR(pr.apiVersion) < 3);
    uint32_t n = 0; real_i.vkEnumerateDeviceExtensionProperties(pd, NULL, &n, NULL);
    VkExtensionProperties *e = calloc(n + 1, sizeof *e); real_i.vkEnumerateDeviceExtensionProperties(pd, NULL, &n, e);
    p->ext = calloc(n + 1, sizeof(char *));
    for (uint32_t i = 0; i < n; i++) p->ext[i] = strdup(e[i].extensionName);
    p->next = n; free(e);
    host_log("vk13emu: %s (device API %u.%u.%u)", p->emu ? "ON, Vulkan 1.3 is emulated" : "off",
             VK_API_VERSION_MAJOR(p->api), VK_API_VERSION_MINOR(p->api), VK_API_VERSION_PATCH(p->api));
    pthread_mutex_unlock(&elock);
    return p;
}
static int has_ext(Pd *p, const char *n) {
    if (!n) return 1;
    for (uint32_t i = 0; i < p->next; i++) if (!strcmp(p->ext[i], n)) return 1;
    return 0;
}

/* ---------------------------------------------------------------- feature / property rows
 * One row = bytes of a Vulkan1x struct answered by bytes of a core-1.1 or extension struct.
 * kind 11/12/13: which VkPhysicalDeviceVulkan1xFeatures/Properties; sType 0: no struct, the
 * VkBool32 is "extension present" (FAKE: always true, see the header). */
typedef struct { const char *ext; VkStructureType st; uint32_t size, soff, len; int kind; uint32_t doff; } Row;
#define FAKE "<fake>"
static int is_fake(const char *e) { return e && !strcmp(e, FAKE); }
#define F(k, D, df, e, st, S, sf) { e, st, sizeof(S), offsetof(S, sf), 4, k, offsetof(D, df) }
#define FX(k, D, df, e) { e, 0, 0, 0, 4, k, offsetof(D, df) }
#define F11(df, S, st) F(11, VkPhysicalDeviceVulkan11Features, df, NULL, st, S, df)
#define F12(df, e, S, st, sf) F(12, VkPhysicalDeviceVulkan12Features, df, e, st, S, sf)
#define F13(df, e, S, st, sf) F(13, VkPhysicalDeviceVulkan13Features, df, e, st, S, sf)
#define ST(x) VK_STRUCTURE_TYPE_##x
static const Row frows[] = {
    F11(storageBuffer16BitAccess, VkPhysicalDevice16BitStorageFeatures, ST(PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES)),
    F11(uniformAndStorageBuffer16BitAccess, VkPhysicalDevice16BitStorageFeatures, ST(PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES)),
    F11(storagePushConstant16, VkPhysicalDevice16BitStorageFeatures, ST(PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES)),
    F11(storageInputOutput16, VkPhysicalDevice16BitStorageFeatures, ST(PHYSICAL_DEVICE_16BIT_STORAGE_FEATURES)),
    F11(multiview, VkPhysicalDeviceMultiviewFeatures, ST(PHYSICAL_DEVICE_MULTIVIEW_FEATURES)),
    F11(multiviewGeometryShader, VkPhysicalDeviceMultiviewFeatures, ST(PHYSICAL_DEVICE_MULTIVIEW_FEATURES)),
    F11(multiviewTessellationShader, VkPhysicalDeviceMultiviewFeatures, ST(PHYSICAL_DEVICE_MULTIVIEW_FEATURES)),
    F11(variablePointersStorageBuffer, VkPhysicalDeviceVariablePointersFeatures, ST(PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES)),
    F11(variablePointers, VkPhysicalDeviceVariablePointersFeatures, ST(PHYSICAL_DEVICE_VARIABLE_POINTERS_FEATURES)),
    F11(protectedMemory, VkPhysicalDeviceProtectedMemoryFeatures, ST(PHYSICAL_DEVICE_PROTECTED_MEMORY_FEATURES)),
    F11(samplerYcbcrConversion, VkPhysicalDeviceSamplerYcbcrConversionFeatures, ST(PHYSICAL_DEVICE_SAMPLER_YCBCR_CONVERSION_FEATURES)),
    F11(shaderDrawParameters, VkPhysicalDeviceShaderDrawParametersFeatures, ST(PHYSICAL_DEVICE_SHADER_DRAW_PARAMETERS_FEATURES)),

    FX(12, VkPhysicalDeviceVulkan12Features, samplerMirrorClampToEdge, "VK_KHR_sampler_mirror_clamp_to_edge"),
    FX(12, VkPhysicalDeviceVulkan12Features, drawIndirectCount, "VK_KHR_draw_indirect_count"),
    F12(storageBuffer8BitAccess, "VK_KHR_8bit_storage", VkPhysicalDevice8BitStorageFeatures, ST(PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES), storageBuffer8BitAccess),
    F12(uniformAndStorageBuffer8BitAccess, "VK_KHR_8bit_storage", VkPhysicalDevice8BitStorageFeatures, ST(PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES), uniformAndStorageBuffer8BitAccess),
    F12(storagePushConstant8, "VK_KHR_8bit_storage", VkPhysicalDevice8BitStorageFeatures, ST(PHYSICAL_DEVICE_8BIT_STORAGE_FEATURES), storagePushConstant8),
    F12(shaderBufferInt64Atomics, "VK_KHR_shader_atomic_int64", VkPhysicalDeviceShaderAtomicInt64Features, ST(PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES), shaderBufferInt64Atomics),
    F12(shaderSharedInt64Atomics, "VK_KHR_shader_atomic_int64", VkPhysicalDeviceShaderAtomicInt64Features, ST(PHYSICAL_DEVICE_SHADER_ATOMIC_INT64_FEATURES), shaderSharedInt64Atomics),
    F12(shaderFloat16, "VK_KHR_shader_float16_int8", VkPhysicalDeviceShaderFloat16Int8Features, ST(PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES), shaderFloat16),
    F12(shaderInt8, "VK_KHR_shader_float16_int8", VkPhysicalDeviceShaderFloat16Int8Features, ST(PHYSICAL_DEVICE_SHADER_FLOAT16_INT8_FEATURES), shaderInt8),
    FX(12, VkPhysicalDeviceVulkan12Features, descriptorIndexing, "VK_EXT_descriptor_indexing"),
#define DI(f) F12(f, "VK_EXT_descriptor_indexing", VkPhysicalDeviceDescriptorIndexingFeatures, ST(PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_FEATURES), f)
    DI(shaderInputAttachmentArrayDynamicIndexing), DI(shaderUniformTexelBufferArrayDynamicIndexing),
    DI(shaderStorageTexelBufferArrayDynamicIndexing), DI(shaderUniformBufferArrayNonUniformIndexing),
    DI(shaderSampledImageArrayNonUniformIndexing), DI(shaderStorageBufferArrayNonUniformIndexing),
    DI(shaderStorageImageArrayNonUniformIndexing), DI(shaderInputAttachmentArrayNonUniformIndexing),
    DI(shaderUniformTexelBufferArrayNonUniformIndexing), DI(shaderStorageTexelBufferArrayNonUniformIndexing),
    DI(descriptorBindingUniformBufferUpdateAfterBind), DI(descriptorBindingSampledImageUpdateAfterBind),
    DI(descriptorBindingStorageImageUpdateAfterBind), DI(descriptorBindingStorageBufferUpdateAfterBind),
    DI(descriptorBindingUniformTexelBufferUpdateAfterBind), DI(descriptorBindingStorageTexelBufferUpdateAfterBind),
    DI(descriptorBindingUpdateUnusedWhilePending), DI(descriptorBindingPartiallyBound),
    DI(descriptorBindingVariableDescriptorCount), DI(runtimeDescriptorArray),
    FX(12, VkPhysicalDeviceVulkan12Features, samplerFilterMinmax, "VK_EXT_sampler_filter_minmax"),
    F12(scalarBlockLayout, "VK_EXT_scalar_block_layout", VkPhysicalDeviceScalarBlockLayoutFeatures, ST(PHYSICAL_DEVICE_SCALAR_BLOCK_LAYOUT_FEATURES), scalarBlockLayout),
    F12(imagelessFramebuffer, "VK_KHR_imageless_framebuffer", VkPhysicalDeviceImagelessFramebufferFeatures, ST(PHYSICAL_DEVICE_IMAGELESS_FRAMEBUFFER_FEATURES), imagelessFramebuffer),
    F12(uniformBufferStandardLayout, "VK_KHR_uniform_buffer_standard_layout", VkPhysicalDeviceUniformBufferStandardLayoutFeatures, ST(PHYSICAL_DEVICE_UNIFORM_BUFFER_STANDARD_LAYOUT_FEATURES), uniformBufferStandardLayout),
    F12(shaderSubgroupExtendedTypes, "VK_KHR_shader_subgroup_extended_types", VkPhysicalDeviceShaderSubgroupExtendedTypesFeatures, ST(PHYSICAL_DEVICE_SHADER_SUBGROUP_EXTENDED_TYPES_FEATURES), shaderSubgroupExtendedTypes),
    F12(separateDepthStencilLayouts, "VK_KHR_separate_depth_stencil_layouts", VkPhysicalDeviceSeparateDepthStencilLayoutsFeatures, ST(PHYSICAL_DEVICE_SEPARATE_DEPTH_STENCIL_LAYOUTS_FEATURES), separateDepthStencilLayouts),
    F12(hostQueryReset, "VK_EXT_host_query_reset", VkPhysicalDeviceHostQueryResetFeatures, ST(PHYSICAL_DEVICE_HOST_QUERY_RESET_FEATURES), hostQueryReset),
    F12(timelineSemaphore, "VK_KHR_timeline_semaphore", VkPhysicalDeviceTimelineSemaphoreFeatures, ST(PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_FEATURES), timelineSemaphore),
#define BDA(f) F12(f, "VK_KHR_buffer_device_address", VkPhysicalDeviceBufferDeviceAddressFeatures, ST(PHYSICAL_DEVICE_BUFFER_DEVICE_ADDRESS_FEATURES), f)
    BDA(bufferDeviceAddress), BDA(bufferDeviceAddressCaptureReplay), BDA(bufferDeviceAddressMultiDevice),
#define VMM(f) F12(f, "VK_KHR_vulkan_memory_model", VkPhysicalDeviceVulkanMemoryModelFeatures, ST(PHYSICAL_DEVICE_VULKAN_MEMORY_MODEL_FEATURES), f)
    VMM(vulkanMemoryModel), VMM(vulkanMemoryModelDeviceScope), VMM(vulkanMemoryModelAvailabilityVisibilityChains),
    FX(12, VkPhysicalDeviceVulkan12Features, shaderOutputViewportIndex, FAKE),
    FX(12, VkPhysicalDeviceVulkan12Features, shaderOutputLayer, FAKE),

    F13(robustImageAccess, "VK_EXT_image_robustness", VkPhysicalDeviceImageRobustnessFeatures, ST(PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES), robustImageAccess),
    F13(inlineUniformBlock, "VK_EXT_inline_uniform_block", VkPhysicalDeviceInlineUniformBlockFeatures, ST(PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES), inlineUniformBlock),
    F13(descriptorBindingInlineUniformBlockUpdateAfterBind, "VK_EXT_inline_uniform_block", VkPhysicalDeviceInlineUniformBlockFeatures, ST(PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_FEATURES), descriptorBindingInlineUniformBlockUpdateAfterBind),
    F13(pipelineCreationCacheControl, "VK_EXT_pipeline_creation_cache_control", VkPhysicalDevicePipelineCreationCacheControlFeatures, ST(PHYSICAL_DEVICE_PIPELINE_CREATION_CACHE_CONTROL_FEATURES), pipelineCreationCacheControl),
    F13(privateData, "VK_EXT_private_data", VkPhysicalDevicePrivateDataFeatures, ST(PHYSICAL_DEVICE_PRIVATE_DATA_FEATURES), privateData),
    F13(shaderDemoteToHelperInvocation, "VK_EXT_shader_demote_to_helper_invocation", VkPhysicalDeviceShaderDemoteToHelperInvocationFeatures, ST(PHYSICAL_DEVICE_SHADER_DEMOTE_TO_HELPER_INVOCATION_FEATURES), shaderDemoteToHelperInvocation),
    F13(shaderTerminateInvocation, "VK_KHR_shader_terminate_invocation", VkPhysicalDeviceShaderTerminateInvocationFeatures, ST(PHYSICAL_DEVICE_SHADER_TERMINATE_INVOCATION_FEATURES), shaderTerminateInvocation),
    F13(subgroupSizeControl, "VK_EXT_subgroup_size_control", VkPhysicalDeviceSubgroupSizeControlFeatures, ST(PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES), subgroupSizeControl),
    F13(computeFullSubgroups, "VK_EXT_subgroup_size_control", VkPhysicalDeviceSubgroupSizeControlFeatures, ST(PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_FEATURES), computeFullSubgroups),
    F13(synchronization2, "VK_KHR_synchronization2", VkPhysicalDeviceSynchronization2Features, ST(PHYSICAL_DEVICE_SYNCHRONIZATION_2_FEATURES), synchronization2),
    F13(textureCompressionASTC_HDR, "VK_EXT_texture_compression_astc_hdr", VkPhysicalDeviceTextureCompressionASTCHDRFeatures, ST(PHYSICAL_DEVICE_TEXTURE_COMPRESSION_ASTC_HDR_FEATURES), textureCompressionASTC_HDR),
    FX(13, VkPhysicalDeviceVulkan13Features, shaderZeroInitializeWorkgroupMemory, FAKE),
    FX(13, VkPhysicalDeviceVulkan13Features, dynamicRendering, FAKE),
    F13(shaderIntegerDotProduct, "VK_KHR_shader_integer_dot_product", VkPhysicalDeviceShaderIntegerDotProductFeatures, ST(PHYSICAL_DEVICE_SHADER_INTEGER_DOT_PRODUCT_FEATURES), shaderIntegerDotProduct),
    FX(13, VkPhysicalDeviceVulkan13Features, maintenance4, FAKE),
};
#define NFROWS (sizeof frows / sizeof *frows)

/* properties: byte ranges (same field order in the extension struct and the Vulkan1x struct) */
#define P(k, D, df, e, st, S, sf, ef) { e, st, sizeof(S), offsetof(S, sf), (uint32_t)(offsetof(S, ef) + sizeof(((S *)0)->ef) - offsetof(S, sf)), k, offsetof(D, df) }
static const Row prows[] = {
    P(11, VkPhysicalDeviceVulkan11Properties, deviceUUID, NULL, ST(PHYSICAL_DEVICE_ID_PROPERTIES), VkPhysicalDeviceIDProperties, deviceUUID, deviceLUIDValid),
    P(11, VkPhysicalDeviceVulkan11Properties, subgroupSize, NULL, ST(PHYSICAL_DEVICE_SUBGROUP_PROPERTIES), VkPhysicalDeviceSubgroupProperties, subgroupSize, subgroupSize),
    P(11, VkPhysicalDeviceVulkan11Properties, subgroupSupportedStages, NULL, ST(PHYSICAL_DEVICE_SUBGROUP_PROPERTIES), VkPhysicalDeviceSubgroupProperties, supportedStages, supportedStages),
    P(11, VkPhysicalDeviceVulkan11Properties, subgroupSupportedOperations, NULL, ST(PHYSICAL_DEVICE_SUBGROUP_PROPERTIES), VkPhysicalDeviceSubgroupProperties, supportedOperations, supportedOperations),
    P(11, VkPhysicalDeviceVulkan11Properties, subgroupQuadOperationsInAllStages, NULL, ST(PHYSICAL_DEVICE_SUBGROUP_PROPERTIES), VkPhysicalDeviceSubgroupProperties, quadOperationsInAllStages, quadOperationsInAllStages),
    P(11, VkPhysicalDeviceVulkan11Properties, pointClippingBehavior, NULL, ST(PHYSICAL_DEVICE_POINT_CLIPPING_PROPERTIES), VkPhysicalDevicePointClippingProperties, pointClippingBehavior, pointClippingBehavior),
    P(11, VkPhysicalDeviceVulkan11Properties, maxMultiviewViewCount, NULL, ST(PHYSICAL_DEVICE_MULTIVIEW_PROPERTIES), VkPhysicalDeviceMultiviewProperties, maxMultiviewViewCount, maxMultiviewInstanceIndex),
    P(11, VkPhysicalDeviceVulkan11Properties, protectedNoFault, NULL, ST(PHYSICAL_DEVICE_PROTECTED_MEMORY_PROPERTIES), VkPhysicalDeviceProtectedMemoryProperties, protectedNoFault, protectedNoFault),
    P(11, VkPhysicalDeviceVulkan11Properties, maxPerSetDescriptors, NULL, ST(PHYSICAL_DEVICE_MAINTENANCE_3_PROPERTIES), VkPhysicalDeviceMaintenance3Properties, maxPerSetDescriptors, maxMemoryAllocationSize),

    P(12, VkPhysicalDeviceVulkan12Properties, driverID, "VK_KHR_driver_properties", ST(PHYSICAL_DEVICE_DRIVER_PROPERTIES), VkPhysicalDeviceDriverProperties, driverID, conformanceVersion),
    P(12, VkPhysicalDeviceVulkan12Properties, denormBehaviorIndependence, "VK_KHR_shader_float_controls", ST(PHYSICAL_DEVICE_FLOAT_CONTROLS_PROPERTIES), VkPhysicalDeviceFloatControlsProperties, denormBehaviorIndependence, shaderRoundingModeRTZFloat64),
    P(12, VkPhysicalDeviceVulkan12Properties, maxUpdateAfterBindDescriptorsInAllPools, "VK_EXT_descriptor_indexing", ST(PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES), VkPhysicalDeviceDescriptorIndexingProperties, maxUpdateAfterBindDescriptorsInAllPools, maxDescriptorSetUpdateAfterBindInputAttachments),
    P(12, VkPhysicalDeviceVulkan12Properties, supportedDepthResolveModes, "VK_KHR_depth_stencil_resolve", ST(PHYSICAL_DEVICE_DEPTH_STENCIL_RESOLVE_PROPERTIES), VkPhysicalDeviceDepthStencilResolveProperties, supportedDepthResolveModes, independentResolve),
    P(12, VkPhysicalDeviceVulkan12Properties, filterMinmaxSingleComponentFormats, "VK_EXT_sampler_filter_minmax", ST(PHYSICAL_DEVICE_SAMPLER_FILTER_MINMAX_PROPERTIES), VkPhysicalDeviceSamplerFilterMinmaxProperties, filterMinmaxSingleComponentFormats, filterMinmaxImageComponentMapping),
    P(12, VkPhysicalDeviceVulkan12Properties, maxTimelineSemaphoreValueDifference, "VK_KHR_timeline_semaphore", ST(PHYSICAL_DEVICE_TIMELINE_SEMAPHORE_PROPERTIES), VkPhysicalDeviceTimelineSemaphoreProperties, maxTimelineSemaphoreValueDifference, maxTimelineSemaphoreValueDifference),

    P(13, VkPhysicalDeviceVulkan13Properties, minSubgroupSize, "VK_EXT_subgroup_size_control", ST(PHYSICAL_DEVICE_SUBGROUP_SIZE_CONTROL_PROPERTIES), VkPhysicalDeviceSubgroupSizeControlProperties, minSubgroupSize, requiredSubgroupSizeStages),
    P(13, VkPhysicalDeviceVulkan13Properties, maxInlineUniformBlockSize, "VK_EXT_inline_uniform_block", ST(PHYSICAL_DEVICE_INLINE_UNIFORM_BLOCK_PROPERTIES), VkPhysicalDeviceInlineUniformBlockProperties, maxInlineUniformBlockSize, maxDescriptorSetUpdateAfterBindInlineUniformBlocks),
    P(13, VkPhysicalDeviceVulkan13Properties, storageTexelBufferOffsetAlignmentBytes, "VK_EXT_texel_buffer_alignment", ST(PHYSICAL_DEVICE_TEXEL_BUFFER_ALIGNMENT_PROPERTIES), VkPhysicalDeviceTexelBufferAlignmentProperties, storageTexelBufferOffsetAlignmentBytes, uniformTexelBufferOffsetSingleTexelAlignment),
    P(13, VkPhysicalDeviceVulkan13Properties, maxBufferSize, "VK_KHR_maintenance4", ST(PHYSICAL_DEVICE_MAINTENANCE_4_PROPERTIES), VkPhysicalDeviceMaintenance4Properties, maxBufferSize, maxBufferSize),
};
#define NPROWS (sizeof prows / sizeof *prows)

typedef struct { VkStructureType sType; void *pNext; } Hdr;

/* The caller's chain must come back in its original order: vkthunk copies the host structs back
 * into the guest's 32-bit ones by position, so a reordered or shortened chain leaves the guest's
 * structs unfilled (run 54: DXVK's robustness2 properties stayed 0 -> divide by zero in d3d9). */
#define CHAIN_MAX 64
typedef struct { Hdr *n[CHAIN_MAX]; int k; } Chain;
static void chain_save(void *head, Chain *c) {
    c->k = 0;
    for (Hdr *q = ((Hdr *)head)->pNext; q && c->k < CHAIN_MAX; q = q->pNext) c->n[c->k++] = q;
}
static void chain_restore(void *head, const Chain *c) {
    Hdr *prev = head;
    for (int i = 0; i < c->k; i++) { prev->pNext = c->n[i]; prev = c->n[i]; }
    prev->pNext = NULL;
}

/* take the Vulkan11/12/13 structs out of a chain; returns them by kind (index 1..3) */
static void unlink_v1x(void *head, int feat, Hdr *out[4]) {
    static const VkStructureType fst[4] = { 0, ST(PHYSICAL_DEVICE_VULKAN_1_1_FEATURES), ST(PHYSICAL_DEVICE_VULKAN_1_2_FEATURES), ST(PHYSICAL_DEVICE_VULKAN_1_3_FEATURES) };
    static const VkStructureType pst[4] = { 0, ST(PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES), ST(PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES), ST(PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES) };
    const VkStructureType *t = feat ? fst : pst;
    for (int k = 0; k < 4; k++) out[k] = NULL;
    for (Hdr *p = head; p && p->pNext; ) {
        Hdr *n = p->pNext; int hit = 0;
        for (int k = 1; k < 4; k++) if (n->sType == t[k]) { out[k] = n; p->pNext = n->pNext; n->pNext = NULL; hit = 1; break; }
        if (!hit) p = n;
    }
}
static int kind_index(int kind) { return kind - 10; }   /* 11->1, 12->2, 13->3 */

/* builds the extension structs the rows need (only those the device has), chains them after
 * `head`; their memory is the arena */
typedef struct { VkStructureType st; Hdr *s; } Made;
static int make_structs(Pd *p, const Row *rows, unsigned nrows, Hdr *const v1x[4], Hdr *head, Made *made) {
    int nm = 0;
    for (unsigned i = 0; i < nrows; i++) {
        const Row *r = &rows[i];
        if (!r->st || !v1x[kind_index(r->kind)] || !has_ext(p, r->ext)) continue;
        int dup = 0; for (int j = 0; j < nm; j++) if (made[j].st == r->st) dup = 1;
        if (dup) continue;
        Hdr *s = vkt_alloc(r->size); memset(s, 0, r->size); s->sType = r->st;
        s->pNext = head->pNext; head->pNext = s;
        made[nm].st = r->st; made[nm++].s = s;
    }
    return nm;
}
static Hdr *made_of(Made *m, int nm, VkStructureType st) { for (int i = 0; i < nm; i++) if (m[i].st == st) return m[i].s; return NULL; }

/* ---------------------------------------------------------------- physical device */
static void VKAPI_CALL e_props(VkPhysicalDevice pd, VkPhysicalDeviceProperties *pr) {
    real_i.vkGetPhysicalDeviceProperties(pd, pr);
    Pd *p = pd_of(pd);
    if (p->emu) pr->apiVersion = VK_MAKE_API_VERSION(0, 1, 3, VK_API_VERSION_PATCH(p->api));
}
static void VKAPI_CALL e_props2(VkPhysicalDevice pd, VkPhysicalDeviceProperties2 *p2) {
    Pd *p = pd_of(pd);
    if (!p->emu) { real_i.vkGetPhysicalDeviceProperties2(pd, p2); return; }
    Chain orig; chain_save(p2, &orig);
    Hdr *v[4]; unlink_v1x(p2, 0, v);
    Made made[32]; int nm = make_structs(p, prows, NPROWS, v, (Hdr *)p2, made);
    real_i.vkGetPhysicalDeviceProperties2(pd, p2);
    p2->properties.apiVersion = VK_MAKE_API_VERSION(0, 1, 3, VK_API_VERSION_PATCH(p->api));
    for (unsigned i = 0; i < NPROWS; i++) {
        const Row *r = &prows[i]; Hdr *d = v[kind_index(r->kind)], *s = made_of(made, nm, r->st);
        if (d && s) memcpy((char *)d + r->doff, (char *)s + r->soff, r->len);
    }
    if (v[3]) {   /* maintenance4 is faked: a buffer size limit the driver keeps */
        VkPhysicalDeviceVulkan13Properties *p13 = (void *)v[3];
        if (!p13->maxBufferSize) p13->maxBufferSize = 1ull << 30;
        if (!p13->storageTexelBufferOffsetAlignmentBytes) {
            p13->storageTexelBufferOffsetAlignmentBytes = p13->uniformTexelBufferOffsetAlignmentBytes = p2->properties.limits.minTexelBufferOffsetAlignment;
        }
    }
    if (v[2]) {
        VkPhysicalDeviceVulkan12Properties *p12 = (void *)v[2];
        p12->framebufferIntegerColorSampleCounts = VK_SAMPLE_COUNT_1_BIT;
    }
    /* testing on a 1.3 driver: report every Vulkan1x property word the emulation left different
     * from the driver's own value (the device's 1.3 path is the reference) */
    if (VK_API_VERSION_MINOR(p->api) >= 3) {
        static int once;
        if (!once++) {
            VkPhysicalDeviceVulkan11Properties n11 = { ST(PHYSICAL_DEVICE_VULKAN_1_1_PROPERTIES) };
            VkPhysicalDeviceVulkan12Properties n12 = { ST(PHYSICAL_DEVICE_VULKAN_1_2_PROPERTIES), &n11 };
            VkPhysicalDeviceVulkan13Properties n13 = { ST(PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES), &n12 };
            VkPhysicalDeviceProperties2 np = { ST(PHYSICAL_DEVICE_PROPERTIES_2), &n13 };
            real_i.vkGetPhysicalDeviceProperties2(pd, &np);
            Hdr *nat[4] = { 0, (Hdr *)&n11, (Hdr *)&n12, (Hdr *)&n13 };
            size_t sz[4] = { 0, sizeof n11, sizeof n12, sizeof n13 };
            for (int k = 1; k < 4; k++) {
                if (!v[k]) continue;
                for (size_t o = 16; o + 4 <= sz[k]; o += 4) {
                    uint32_t a, b; memcpy(&a, (char *)v[k] + o, 4); memcpy(&b, (char *)nat[k] + o, 4);
                    if (a != b) host_log("vk13emu: Vulkan1%d properties +%zu: emulated %08x, driver %08x", k, o, a, b);
                }
            }
        }
    }
    /* the caller's chain as it was (Vulkan1x structs in place, our own structs gone) */
    chain_restore(p2, &orig);
    static int listed;
    if (listed++ < 12)
        for (Hdr *q = p2->pNext; q; q = q->pNext) {
            uint32_t w[4]; memcpy(w, (char *)q + sizeof(Hdr), sizeof w);
            host_log("vk13emu: properties chain sType %u at guest %08x: %08x %08x %08x %08x", (unsigned)q->sType, (unsigned)((uint8_t *)q - MB), w[0], w[1], w[2], w[3]);
        }
}
static void VKAPI_CALL e_feats2(VkPhysicalDevice pd, VkPhysicalDeviceFeatures2 *f2) {
    Pd *p = pd_of(pd);
    if (!p->emu) { real_i.vkGetPhysicalDeviceFeatures2(pd, f2); return; }
    Chain orig; chain_save(f2, &orig);
    Hdr *v[4]; unlink_v1x(f2, 1, v);
    Made made[48]; int nm = make_structs(p, frows, NFROWS, v, (Hdr *)f2, made);
    real_i.vkGetPhysicalDeviceFeatures2(pd, f2);
    for (unsigned i = 0; i < NFROWS; i++) {
        const Row *r = &frows[i]; Hdr *d = v[kind_index(r->kind)];
        if (!d) continue;
        VkBool32 b = 0;
        if (!r->st) b = is_fake(r->ext) || has_ext(p, r->ext);
        else { Hdr *s = made_of(made, nm, r->st); if (s) memcpy(&b, (char *)s + r->soff, 4); }
        memcpy((char *)d + r->doff, &b, 4);
    }
    chain_restore(f2, &orig);
}
/* VkFormatProperties3 (core 1.3) from the 32-bit flags */
static void VKAPI_CALL e_fmt2(VkPhysicalDevice pd, VkFormat fmt, VkFormatProperties2 *fp) {
    Pd *p = pd_of(pd);
    Hdr *f3 = NULL;
    Chain orig; chain_save(fp, &orig);
    if (p->emu && !has_ext(p, "VK_KHR_format_feature_flags2"))
        for (Hdr *q = (Hdr *)fp; q && q->pNext; q = q->pNext)
            if (((Hdr *)q->pNext)->sType == ST(FORMAT_PROPERTIES_3)) { f3 = q->pNext; q->pNext = f3->pNext; f3->pNext = NULL; break; }
    real_i.vkGetPhysicalDeviceFormatProperties2(pd, fmt, fp);
    if (!f3) return;
    chain_restore(fp, &orig);
    VkFormatProperties3 *o = (void *)f3;
    VkPhysicalDeviceFeatures ft; real_i.vkGetPhysicalDeviceFeatures(pd, &ft);
    VkFormatFeatureFlags2 extra = 0;
    const VkFormatFeatureFlags fl[3] = { fp->formatProperties.linearTilingFeatures, fp->formatProperties.optimalTilingFeatures, fp->formatProperties.bufferFeatures };
    VkFormatFeatureFlags2 *dst[3] = { &o->linearTilingFeatures, &o->optimalTilingFeatures, &o->bufferFeatures };
    for (int i = 0; i < 3; i++) {
        extra = 0;
        if (fl[i] & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT) {
            if (ft.shaderStorageImageReadWithoutFormat) extra |= VK_FORMAT_FEATURE_2_STORAGE_READ_WITHOUT_FORMAT_BIT;
            if (ft.shaderStorageImageWriteWithoutFormat) extra |= VK_FORMAT_FEATURE_2_STORAGE_WRITE_WITHOUT_FORMAT_BIT;
        }
        if ((fl[i] & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) && (fl[i] & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT))
            extra |= VK_FORMAT_FEATURE_2_SAMPLED_IMAGE_DEPTH_COMPARISON_BIT;
        *dst[i] = (VkFormatFeatureFlags2)fl[i] | extra;
    }
    f3->pNext = fp->pNext; fp->pNext = f3;
}

void vk13emu_instance(VktDisp *d) {
    memcpy(&real_i, d, sizeof real_i); have_inst = 1;
    d->vkGetPhysicalDeviceProperties = e_props;
    d->vkGetPhysicalDeviceProperties2 = e_props2;
    d->vkGetPhysicalDeviceFeatures2 = e_feats2;
    d->vkGetPhysicalDeviceFormatProperties2 = e_fmt2;
}
int vk13emu_active(VkPhysicalDevice pd) { return have_inst && pd_of(pd)->emu; }

/* ---------------------------------------------------------------- vkCreateDevice */
/* Rewrites the create info: Vulkan11/12/13Features -> the structs and extensions the device
 * has. *names is replaced by a list with the needed extensions added. */
static VkPhysicalDevice gp_pd_set; static int gd_exec; static int store_none;
void vk13emu_device_info(VkPhysicalDevice pd, VkDeviceCreateInfo *ci) {
    gp_pd_set = pd;
    Pd *p = pd_of(pd);
    Hdr *v[4]; unlink_v1x(ci, 1, v);
    const char **names = vkt_alloc(sizeof(char *) * (ci->enabledExtensionCount + 64));
    uint32_t n = 0;
    for (uint32_t i = 0; i < ci->enabledExtensionCount; i++) names[n++] = ci->ppEnabledExtensionNames[i];
#define ADD_EXT(e) do { int have_ = 0; for (uint32_t j_ = 0; j_ < n; j_++) if (!strcmp(names[j_], (e))) have_ = 1; \
                        if (!have_ && has_ext(p, (e))) names[n++] = (e); } while (0)
    Made made[48]; int nm = 0;
    for (unsigned i = 0; i < NFROWS; i++) {
        const Row *r = &frows[i]; Hdr *d = v[kind_index(r->kind)];
        if (!d) continue;
        VkBool32 b; memcpy(&b, (char *)d + r->doff, 4);
        if (!b || is_fake(r->ext)) continue;
        if (r->ext) ADD_EXT(r->ext);
        if (!r->st || !has_ext(p, r->ext)) continue;
        Hdr *s = made_of(made, nm, r->st);
        if (!s) {
            /* the caller may already chain this struct itself (it reads features that way too) */
            for (Hdr *q = (Hdr *)ci->pNext; q; q = q->pNext) if (q->sType == r->st) s = q;
            if (!s) { s = vkt_alloc(r->size); memset(s, 0, r->size); s->sType = r->st; s->pNext = (void *)ci->pNext; ci->pNext = s; }
            made[nm].st = r->st; made[nm++].s = s;
        }
        memcpy((char *)s + r->soff, &b, 4);
    }
    /* what the emulation itself uses */
    ADD_EXT("VK_KHR_create_renderpass2");
    ADD_EXT("VK_KHR_depth_stencil_resolve");
    if (v[3]) {   /* features the d3d9 path asks for by name in 1.3 */
        VkPhysicalDeviceVulkan13Features *f13 = (void *)v[3];
        if (f13->synchronization2) ADD_EXT("VK_KHR_synchronization2");
    }
    ADD_EXT("VK_KHR_copy_commands2");
    ADD_EXT("VK_EXT_extended_dynamic_state");
    ADD_EXT("VK_KHR_driver_properties");
    { const char *e = getenv("L4D2_STORENONE"); int want = e && atoi(e);
      store_none = want && has_ext(p, "VK_QCOM_render_pass_store_ops"); if (store_none) ADD_EXT("VK_QCOM_render_pass_store_ops");
      host_log("vk13emu: read-only attachments %s (VK_QCOM_render_pass_store_ops %s)", store_none ? "not written back" : "written back", has_ext(p, "VK_QCOM_render_pass_store_ops") ? "yes" : "no"); }
    /* core in 1.2, so DXVK does not ask for it, but this is a 1.1 device: without it the driver may ignore the
     * list of view formats on mutable images and turn framebuffer compression off for them */
    { const char *e = getenv("L4D2_FMTLIST"); if (!e || atoi(e)) ADD_EXT("VK_KHR_image_format_list"); }
    { const char *e = getenv("L4D2_GPUDRAW");   /* the driver's own shader statistics, for the per-draw list */
      if (e && atoi(e) > 0 && has_ext(p, "VK_KHR_pipeline_executable_properties")) {
          ADD_EXT("VK_KHR_pipeline_executable_properties"); gd_exec = 1;
          VkPhysicalDevicePipelineExecutablePropertiesFeaturesKHR *f = vkt_alloc(sizeof *f); memset(f, 0, sizeof *f);
          f->sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PIPELINE_EXECUTABLE_PROPERTIES_FEATURES_KHR; f->pipelineExecutableInfo = VK_TRUE; f->pNext = (void *)ci->pNext; ci->pNext = f;
      } }
    { const char *e = getenv("L4D2_ROBUST");
      if (e && !atoi(e)) {   /* test: no bounds checks in shaders */
          int hit = 0;
          for (Hdr *q = (Hdr *)ci->pNext; q; q = q->pNext) {
              if (q->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ROBUSTNESS_2_FEATURES_EXT) { VkPhysicalDeviceRobustness2FeaturesEXT *f = (void *)q; f->robustBufferAccess2 = f->robustImageAccess2 = 0; hit |= 1; }
              if (q->sType == ST(PHYSICAL_DEVICE_IMAGE_ROBUSTNESS_FEATURES)) { ((VkPhysicalDeviceImageRobustnessFeatures *)q)->robustImageAccess = 0; hit |= 2; }
              if (q->sType == VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2) { ((VkPhysicalDeviceFeatures2 *)q)->features.robustBufferAccess = 0; hit |= 4; }
          }
          if (ci->pEnabledFeatures) { ((VkPhysicalDeviceFeatures *)ci->pEnabledFeatures)->robustBufferAccess = 0; hit |= 8; }
          host_log("vk13emu: robust access off (%d)", hit);
      } }
    ci->ppEnabledExtensionNames = names; ci->enabledExtensionCount = n;
    host_log("vk13emu: device created with %u extensions (Vulkan 1.1/1.2/1.3 features mapped to %d structs)", n, nm);
}

/* ---------------------------------------------------------------- object tracking */
typedef struct { uint64_t k; VkFormat fmt; VkSampleCountFlagBits samples; int drawable; uint64_t img; uint32_t w, h, usage; int eye; } Obj;
typedef struct { Obj *t; unsigned cap, n; } Map;
static Map images, views;
static Obj *map_get(Map *m, uint64_t k, int make) {
    if (make && (m->n + 1) * 2 > m->cap) {
        unsigned nc = m->cap ? m->cap * 2 : 4096; Obj *nt = calloc(nc, sizeof *nt);
        for (unsigned i = 0; i < m->cap; i++) if (m->t[i].k && m->t[i].k != 1) {
            unsigned h = (unsigned)((m->t[i].k * 0x9E3779B97F4A7C15ull) >> 40) & (nc - 1);
            while (nt[h].k) h = (h + 1) & (nc - 1);
            nt[h] = m->t[i];
        }
        free(m->t); m->t = nt; m->cap = nc;
    }
    if (!m->cap) return NULL;
    unsigned h = (unsigned)((k * 0x9E3779B97F4A7C15ull) >> 40) & (m->cap - 1), tomb = ~0u;
    for (unsigned i = 0; i < m->cap; i++, h = (h + 1) & (m->cap - 1)) {
        if (m->t[h].k == k) return &m->t[h];
        if (m->t[h].k == 1 && tomb == ~0u) tomb = h;
        if (!m->t[h].k) {
            if (!make) return NULL;
            if (tomb != ~0u) h = tomb;
            m->t[h].k = k; m->n++; return &m->t[h];
        }
    }
    return NULL;
}
static void map_del(Map *m, uint64_t k) { Obj *o = map_get(m, k, 0); if (o) { o->k = 1; m->n--; } }

static VktDisp real_d;
static VkDevice edev;

static int gp_img = -1;
/* L4D2_GPUPROF: what the textures look like by format and mip levels, and each new sampler */
static struct { int fmt; uint32_t lv, n; uint64_t px; } gp_tx[128]; static unsigned gp_ntx, gp_txall;
static VkResult VKAPI_CALL e_create_sampler(VkDevice d, const VkSamplerCreateInfo *ci, const VkAllocationCallbacks *a, VkSampler *s) {
    host_log("gpusampler: mag %d min %d mip %d lod %.2f..%.2f bias %.2f aniso %d %.0f compare %d", ci->magFilter, ci->minFilter, ci->mipmapMode, ci->minLod, ci->maxLod, ci->mipLodBias, ci->anisotropyEnable, ci->maxAnisotropy, ci->compareEnable);
    static int lim = -1; if (lim < 0) { const char *e = getenv("L4D2_ANISO"); lim = e ? atoi(e) : 0; }   /* test: cap the anisotropy */
    VkSamplerCreateInfo c2 = *ci; if (lim > 0 && c2.anisotropyEnable && c2.maxAnisotropy > lim) { c2.maxAnisotropy = (float)lim; if (lim == 1) c2.anisotropyEnable = VK_FALSE; }
    /* L4D2_LODBIAS: the world's textures from a finer level, for eye pictures smaller than the headset's own size */
    static float lb = 99; if (lb == 99) { const char *e = getenv("L4D2_LODBIAS"); lb = e ? (float)atof(e) : 0; }
    if (lb && c2.anisotropyEnable && ci->maxLod > 1) c2.mipLodBias += lb;
    static int tt = -1; if (tt < 0) { const char *e = getenv("L4D2_TEXTEST"); tt = e ? atoi(e) : 0; }   /* test: 1 = almost free texture reads, 2 = no trilinear, 3 = both lod clamp and filters kept */
    if (tt == 1 && ci->maxLod > 1) { c2.anisotropyEnable = VK_FALSE; c2.magFilter = c2.minFilter = VK_FILTER_NEAREST; c2.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST; c2.minLod = 6; }
    if (tt == 2) c2.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    if (tt == 3 && ci->maxLod > 1) c2.minLod = 6;
    return real_d.vkCreateSampler(d, &c2, a, s);
}
static VkResult VKAPI_CALL e_create_image(VkDevice d, const VkImageCreateInfo *ci, const VkAllocationCallbacks *a, VkImage *img) {
    if (gp_img < 0) { const char *e = getenv("L4D2_GPUPROF"); gp_img = e && atoi(e) > 0; }
    if (gp_img && (ci->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)) && ci->extent.width >= 512) {
        char ch[200] = ""; int n = 0;
        for (const VkBaseInStructure *q = ci->pNext; q; q = q->pNext) {
            n += snprintf(ch + n, sizeof ch - n, " s%d", (int)q->sType);
            if (q->sType == VK_STRUCTURE_TYPE_IMAGE_FORMAT_LIST_CREATE_INFO) { const VkImageFormatListCreateInfo *fl = (const void *)q; n += snprintf(ch + n, sizeof ch - n, "(formats"); for (uint32_t i = 0; i < fl->viewFormatCount && i < 4; i++) n += snprintf(ch + n, sizeof ch - n, " %d", fl->pViewFormats[i]); n += snprintf(ch + n, sizeof ch - n, ")"); }
        }
        host_log("gpuimage: %ux%u fmt %d flags %x usage %x tiling %d samples %d levels %u layout %d chain%s", ci->extent.width, ci->extent.height, ci->format, ci->flags, ci->usage, (int)ci->tiling, (int)ci->samples, ci->mipLevels, (int)ci->initialLayout, ch);
    }
    if (gp_img && !(ci->usage & (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT))) {
        pthread_mutex_lock(&elock); unsigned i; uint32_t lv = ci->mipLevels > 1 ? 2 : 1;
        for (i = 0; i < gp_ntx && (gp_tx[i].fmt != (int)ci->format * 10 + (int)ci->tiling || gp_tx[i].lv != lv); i++) ;
        if (i < 128) { if (i == gp_ntx) { gp_ntx++; gp_tx[i].fmt = (int)ci->format * 10 + (int)ci->tiling; gp_tx[i].lv = lv; } gp_tx[i].n++; gp_tx[i].px += (uint64_t)ci->extent.width * ci->extent.height * ci->arrayLayers; }
        if (++gp_txall % 1000 == 0) for (i = 0; i < gp_ntx; i++) host_log("gputex@%u: fmt %d tiling %d %s: %u textures, %.1f Mpixel", gp_txall, gp_tx[i].fmt / 10, gp_tx[i].fmt % 10, gp_tx[i].lv > 1 ? "mips" : "no mips", gp_tx[i].n, gp_tx[i].px / 1e6);
        pthread_mutex_unlock(&elock);
    }
    VkResult r = real_d.vkCreateImage(d, ci, a, img);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&elock);
        Obj *o = map_get(&images, (uint64_t)*img, 1); o->fmt = ci->format; o->samples = ci->samples; o->w = ci->extent.width; o->h = ci->extent.height; o->usage = ci->usage;
        o->drawable = (ci->usage & VK_IMAGE_USAGE_SAMPLED_BIT) && (ci->flags & VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT) && ci->samples == VK_SAMPLE_COUNT_1_BIT;
        o->eye = 0;
        pthread_mutex_unlock(&elock);
    }
    return r;
}
/* may our eye copy read this image through an sRGB view? (vr_xr_android.c) */
int vk13_image_drawable(VkImage img) {
    pthread_mutex_lock(&elock); Obj *o = map_get(&images, (uint64_t)img, 0); int r = o && o->drawable; if (r) o->eye = 1;   /* only asked about pictures that go to the headset */
    pthread_mutex_unlock(&elock);
    return r;
}
/* our copies to the headset read game images from another thread: an image is not destroyed while one is being recorded,
 * and a destroyed one is not read (crash in vkCmdCopyImage at a level change, long test 2026-12-22) */
static pthread_mutex_t use_mx = PTHREAD_MUTEX_INITIALIZER;
void vk13_images_hold(void) { pthread_mutex_lock(&use_mx); }
void vk13_images_release(void) { pthread_mutex_unlock(&use_mx); }
int vk13_image_fits(VkImage img, uint32_t w, uint32_t h) {
    if (!real_d.vkCreateImage) return 1;   /* not emulating: images are not tracked */
    pthread_mutex_lock(&elock); Obj *o = map_get(&images, (uint64_t)img, 0); int r = o && o->w >= w && o->h >= h; pthread_mutex_unlock(&elock);
    return r;
}
static void bk_forget(VkImage img);
static void ms_forget(VkImage img);
static void ms_stale_l(VkImage game);
static void VKAPI_CALL e_destroy_image(VkDevice d, VkImage img, const VkAllocationCallbacks *a) {
#ifdef __ANDROID__
    void vrb_image_gone(VkImage img);
#endif
    pthread_mutex_lock(&use_mx);
#ifdef __ANDROID__
    vrb_image_gone(img);
#endif
    pthread_mutex_lock(&elock); map_del(&images, (uint64_t)img); bk_forget(img); ms_forget(img); pthread_mutex_unlock(&elock);
    pthread_mutex_unlock(&use_mx);
    real_d.vkDestroyImage(d, img, a);
}
static VkResult VKAPI_CALL e_create_view(VkDevice d, const VkImageViewCreateInfo *ci, const VkAllocationCallbacks *a, VkImageView *v) {
    VkResult r = real_d.vkCreateImageView(d, ci, a, v);
    if (r == VK_SUCCESS) {
        pthread_mutex_lock(&elock);
        Obj *im = map_get(&images, (uint64_t)ci->image, 0);
        Obj *o = map_get(&views, (uint64_t)*v, 1); o->fmt = ci->format; o->samples = im ? im->samples : VK_SAMPLE_COUNT_1_BIT; o->img = (uint64_t)ci->image;
        pthread_mutex_unlock(&elock);
    }
    return r;
}
static void fb_forget_view(VkImageView v);
static void VKAPI_CALL e_destroy_view(VkDevice d, VkImageView v, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&elock); map_del(&views, (uint64_t)v); fb_forget_view(v); pthread_mutex_unlock(&elock);
    real_d.vkDestroyImageView(d, v, a);
}
static Obj view_info(VkImageView v) {
    Obj r = { 0, VK_FORMAT_UNDEFINED, VK_SAMPLE_COUNT_1_BIT };
    Obj *o = map_get(&views, (uint64_t)v, 0);
    if (o) r = *o;
    return r;
}

/* ---------------------------------------------------------------- render passes */
#define MAXC 8
typedef struct {
    uint32_t ncol; uint32_t flags;
    VkFormat cf[MAXC]; VkSampleCountFlagBits cs[MAXC];
    uint8_t cload[MAXC], cstore[MAXC]; VkImageLayout clay[MAXC];
    VkFormat rf[MAXC]; VkImageLayout rlay[MAXC];          /* resolve (VK_FORMAT_UNDEFINED: none) */
    VkFormat df; VkSampleCountFlagBits ds;
    uint8_t dload, dstore, sload, sstore; VkImageLayout dlay, slay;
    VkFormat drf; VkImageLayout drlay, srlay; VkResolveModeFlagBits dmode, smode;
} RpKey;
typedef struct { RpKey k; VkRenderPass rp; } RpEnt;
static RpEnt *rps; static unsigned nrps, caprps;

static int is_depth(VkFormat f) {
    switch (f) {
    case VK_FORMAT_D16_UNORM: case VK_FORMAT_X8_D24_UNORM_PACK32: case VK_FORMAT_D32_SFLOAT:
    case VK_FORMAT_D16_UNORM_S8_UINT: case VK_FORMAT_D24_UNORM_S8_UINT: case VK_FORMAT_D32_SFLOAT_S8_UINT: return 1;
    default: return 0;
    }
}
static int is_stencil(VkFormat f) {
    return f == VK_FORMAT_S8_UINT || f == VK_FORMAT_D16_UNORM_S8_UINT || f == VK_FORMAT_D24_UNORM_S8_UINT || f == VK_FORMAT_D32_SFLOAT_S8_UINT;
}
/* load/store ops a 1.1 device has */
static VkAttachmentLoadOp lop(int op) { return op == VK_ATTACHMENT_LOAD_OP_CLEAR || op == VK_ATTACHMENT_LOAD_OP_DONT_CARE ? (VkAttachmentLoadOp)op : VK_ATTACHMENT_LOAD_OP_LOAD; }
/* STORE_OP_NONE (1000301000, 200 once cut to a byte) = DXVK's read-only attachments: kept as NONE when the device has
 * VK_QCOM_render_pass_store_ops (same value) and L4D2_STORENONE=1, else STORE (writes the unchanged picture back).
 * Quest 2 has the extension; NONE measured no faster (quiet 33.7 vs 33.6 pairs/s), so off by default. */
static int store_none;
static VkAttachmentStoreOp sop(int op) { return op == VK_ATTACHMENT_STORE_OP_DONT_CARE ? VK_ATTACHMENT_STORE_OP_DONT_CARE : op == 200 && store_none ? (VkAttachmentStoreOp)1000301000 : VK_ATTACHMENT_STORE_OP_STORE; }

static VkRenderPass rp_get(const RpKey *k) {
    for (unsigned i = 0; i < nrps; i++) if (!memcmp(&rps[i].k, k, sizeof *k)) return rps[i].rp;
    VkAttachmentDescription2 at[2 * MAXC + 2]; VkAttachmentReference2 cref[MAXC], rref[MAXC], dref, drref;
    VkAttachmentDescriptionStencilLayout asl[2]; VkAttachmentReferenceStencilLayout rsl[2];
    uint32_t na = 0; memset(at, 0, sizeof at);
    int sep = 0;
    for (uint32_t i = 0; i < k->ncol; i++) {
        memset(&cref[i], 0, sizeof cref[i]); cref[i].sType = ST(ATTACHMENT_REFERENCE_2);
        memset(&rref[i], 0, sizeof rref[i]); rref[i].sType = ST(ATTACHMENT_REFERENCE_2);
        if (k->cf[i] == VK_FORMAT_UNDEFINED) { cref[i].attachment = VK_ATTACHMENT_UNUSED; rref[i].attachment = VK_ATTACHMENT_UNUSED; continue; }
        VkAttachmentDescription2 *a = &at[na]; a->sType = ST(ATTACHMENT_DESCRIPTION_2);
        a->format = k->cf[i]; a->samples = k->cs[i]; a->loadOp = lop(k->cload[i]); a->storeOp = sop(k->cstore[i]);
        a->stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; a->stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a->initialLayout = a->finalLayout = k->clay[i];
        cref[i].attachment = na++; cref[i].layout = k->clay[i]; cref[i].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        if (k->rf[i] != VK_FORMAT_UNDEFINED) {
            VkAttachmentDescription2 *b = &at[na]; b->sType = ST(ATTACHMENT_DESCRIPTION_2);
            b->format = k->rf[i]; b->samples = VK_SAMPLE_COUNT_1_BIT; b->loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; b->storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            b->stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; b->stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
            b->initialLayout = b->finalLayout = k->rlay[i];
            rref[i].attachment = na++; rref[i].layout = k->rlay[i]; rref[i].aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        } else rref[i].attachment = VK_ATTACHMENT_UNUSED;
    }
    int any_resolve = 0; for (uint32_t i = 0; i < k->ncol; i++) if (k->rf[i] != VK_FORMAT_UNDEFINED) any_resolve = 1;
    memset(&dref, 0, sizeof dref); dref.sType = ST(ATTACHMENT_REFERENCE_2); dref.attachment = VK_ATTACHMENT_UNUSED;
    memset(&drref, 0, sizeof drref); drref.sType = ST(ATTACHMENT_REFERENCE_2); drref.attachment = VK_ATTACHMENT_UNUSED;
    if (k->df != VK_FORMAT_UNDEFINED) {
        VkAttachmentDescription2 *a = &at[na]; a->sType = ST(ATTACHMENT_DESCRIPTION_2);
        a->format = k->df; a->samples = k->ds;
        a->loadOp = lop(k->dload); a->storeOp = sop(k->dstore); a->stencilLoadOp = lop(k->sload); a->stencilStoreOp = sop(k->sstore);
        a->initialLayout = a->finalLayout = k->dlay;
        dref.attachment = na; dref.layout = k->dlay;
        dref.aspectMask = (is_depth(k->df) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (is_stencil(k->df) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        if (is_stencil(k->df) && k->slay != k->dlay) {   /* separate depth and stencil layouts */
            sep = 1;
            memset(&asl[0], 0, sizeof asl[0]); asl[0].sType = ST(ATTACHMENT_DESCRIPTION_STENCIL_LAYOUT);
            asl[0].stencilInitialLayout = asl[0].stencilFinalLayout = k->slay; a->pNext = &asl[0];
            memset(&rsl[0], 0, sizeof rsl[0]); rsl[0].sType = ST(ATTACHMENT_REFERENCE_STENCIL_LAYOUT);
            rsl[0].stencilLayout = k->slay; dref.pNext = &rsl[0];
        }
        na++;
        if (k->drf != VK_FORMAT_UNDEFINED) {
            VkAttachmentDescription2 *b = &at[na]; b->sType = ST(ATTACHMENT_DESCRIPTION_2);
            b->format = k->drf; b->samples = VK_SAMPLE_COUNT_1_BIT;
            b->loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; b->storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            b->stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; b->stencilStoreOp = VK_ATTACHMENT_STORE_OP_STORE;
            b->initialLayout = b->finalLayout = k->drlay;
            /* our own resolve (ms_*) into a depth picture the game holds read-only: writable inside the pass only */
            drref.attachment = na++; drref.layout = k->drlay == VK_IMAGE_LAYOUT_GENERAL ? k->drlay : VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL; drref.aspectMask = dref.aspectMask;
        }
    }
    (void)sep; (void)rsl;
    VkSubpassDescriptionDepthStencilResolve dsr = { ST(SUBPASS_DESCRIPTION_DEPTH_STENCIL_RESOLVE) };
    VkSubpassDescription2 sp; memset(&sp, 0, sizeof sp); sp.sType = ST(SUBPASS_DESCRIPTION_2);
    sp.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    sp.colorAttachmentCount = k->ncol; sp.pColorAttachments = k->ncol ? cref : NULL;
    sp.pResolveAttachments = any_resolve ? rref : NULL;
    sp.pDepthStencilAttachment = k->df != VK_FORMAT_UNDEFINED ? &dref : NULL;
    if (drref.attachment != VK_ATTACHMENT_UNUSED) {
        dsr.depthResolveMode = k->dmode; dsr.stencilResolveMode = k->smode; dsr.pDepthStencilResolveAttachment = &drref;
        sp.pNext = &dsr;
    }
    /* a self-dependency so DXVK's barriers inside a pass (render target feedback) are valid */
    VkSubpassDependency2 dep[3]; memset(dep, 0, sizeof dep);
    VkPipelineStageFlags gfx = VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT |
        VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    VkAccessFlags acc = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_INPUT_ATTACHMENT_READ_BIT |
        VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
        VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    dep[0].sType = ST(SUBPASS_DEPENDENCY_2); dep[0].srcSubpass = 0; dep[0].dstSubpass = 0;
    dep[0].srcStageMask = gfx; dep[0].dstStageMask = gfx; dep[0].srcAccessMask = acc; dep[0].dstAccessMask = acc;
    dep[0].dependencyFlags = VK_DEPENDENCY_BY_REGION_BIT;
    /* dynamic rendering has no implicit external dependencies; keep the render pass equally
     * weak (DXVK puts its own barriers before and after) */
    dep[1].sType = ST(SUBPASS_DEPENDENCY_2); dep[1].srcSubpass = VK_SUBPASS_EXTERNAL; dep[1].dstSubpass = 0;
    dep[1].srcStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT; dep[1].dstStageMask = VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT;
    dep[2].sType = ST(SUBPASS_DEPENDENCY_2); dep[2].srcSubpass = 0; dep[2].dstSubpass = VK_SUBPASS_EXTERNAL;
    dep[2].srcStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT; dep[2].dstStageMask = VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT;
    VkRenderPassCreateInfo2 rci; memset(&rci, 0, sizeof rci); rci.sType = ST(RENDER_PASS_CREATE_INFO_2);
    rci.attachmentCount = na; rci.pAttachments = at; rci.subpassCount = 1; rci.pSubpasses = &sp;
    rci.dependencyCount = 3; rci.pDependencies = dep;
    /* experiment switch: L4D2_RP_NOSELFDEP=1 leaves the self-dependency out (a tiler may fall back
     * from on-chip tile rendering to direct memory rendering for passes that have one) */
    { static int nsd = -1; if (nsd < 0) { const char *e = getenv("L4D2_RP_NOSELFDEP"); nsd = e && atoi(e) > 0; if (nsd) host_log("vk13emu: render passes without self-dependency"); }
      if (nsd) { rci.dependencyCount = 2; rci.pDependencies = dep + 1; } }
    VkRenderPass rp = VK_NULL_HANDLE;
    VkResult r = real_d.vkCreateRenderPass2(edev, &rci, NULL, &rp);
    if (r != VK_SUCCESS) { host_log("vk13emu: vkCreateRenderPass2 -> %d (%u colours, depth %d)", r, k->ncol, k->df); return VK_NULL_HANDLE; }
    if (nrps == caprps) { caprps = caprps ? caprps * 2 : 256; rps = realloc(rps, caprps * sizeof *rps); }
    rps[nrps].k = *k; rps[nrps++].rp = rp;
    return rp;
}

/* ---------------------------------------------------------------- framebuffers */
typedef struct { VkRenderPass rp; uint32_t n, w, h, layers; VkImageView v[2 * MAXC + 2]; VkFramebuffer fb; } FbEnt;
static FbEnt *fbs; static unsigned nfbs, capfbs;
static void fb_forget_view(VkImageView v) {   /* elock held */
    for (unsigned i = 0; i < nfbs; ) {
        int uses = 0;
        for (uint32_t j = 0; j < fbs[i].n; j++) if (fbs[i].v[j] == v) uses = 1;
        if (uses) { real_d.vkDestroyFramebuffer(edev, fbs[i].fb, NULL); fbs[i] = fbs[--nfbs]; }
        else i++;
    }
}
static VkFramebuffer fb_get(VkRenderPass rp, const VkImageView *v, uint32_t n, uint32_t w, uint32_t h, uint32_t layers) {
    for (unsigned i = 0; i < nfbs; i++) {
        FbEnt *e = &fbs[i];
        if (e->rp == rp && e->n == n && e->w == w && e->h == h && e->layers == layers && !memcmp(e->v, v, n * sizeof *v)) return e->fb;
    }
    VkFramebufferCreateInfo fci; memset(&fci, 0, sizeof fci); fci.sType = ST(FRAMEBUFFER_CREATE_INFO);
    fci.renderPass = rp; fci.attachmentCount = n; fci.pAttachments = v; fci.width = w; fci.height = h; fci.layers = layers ? layers : 1;
    VkFramebuffer fb = VK_NULL_HANDLE;
    VkResult r = real_d.vkCreateFramebuffer(edev, &fci, NULL, &fb);
    if (r != VK_SUCCESS) { host_log("vk13emu: vkCreateFramebuffer -> %d (%ux%u, %u views)", r, w, h, n); return VK_NULL_HANDLE; }
    if (nfbs == capfbs) { capfbs = capfbs ? capfbs * 2 : 512; fbs = realloc(fbs, capfbs * sizeof *fbs); }
    FbEnt *e = &fbs[nfbs++]; e->rp = rp; e->n = n; e->w = w; e->h = h; e->layers = layers; memcpy(e->v, v, n * sizeof *v); e->fb = fb;
    return fb;
}

/* ---------------------------------------------------------------- picture copies nobody sees
 * 1. The mod draws its aim line into the finished eye pictures. Before that it copies each eye to a backup, and at the
 *    start of the next frame copies the backup back, where the new frame paints over all of it: 4 full-size copies a
 *    frame. A backup is a render target that cannot be sampled, so only copies can read it. Once the pair (eye ->
 *    backup, backup -> eye) has been seen 3 times with a repaint of the eye in between, both are left out; when a frame
 *    does not repaint the eye (no pass that clears depth), the copies are done again for the next 100 frames.
 * 2. The mod stretches one eye into the back buffer for the monitor's window, and DXVK draws that into the window's
 *    swapchain. There is no window here. Both stay when L4D2_SHOT wants pictures.
 * L4D2_SKIPCOPIES=0 does everything as the mod asks (bit 1 = the backups, bit 2 = the window). */
static struct { VkImage eye, bk; int pairs, valid, painted, hold, banned; } bk_t[4];
static uint64_t sk_n[3]; static __thread int dead_pass;
static int sk_on(int bit) {
    static int m = -1;
    if (m < 0) { const char *e = getenv("L4D2_SKIPCOPIES"); m = e ? atoi(e) : 3; e = getenv("L4D2_SHOT"); if (e && *e) m &= ~2; host_log("vk13emu: unseen picture copies left out: %s%s", m & 1 ? "aim line backups " : "", m & 2 ? "monitor window" : ""); }
    return m & bit;
}
static void bk_forget(VkImage img) { for (int i = 0; i < 4; i++) if (bk_t[i].bk == img || bk_t[i].eye == img) memset(&bk_t[i], 0, sizeof bk_t[i]); }
static void bk_painted(VkImage img) { for (int i = 0; i < 4; i++) if (bk_t[i].bk && bk_t[i].eye == img) bk_t[i].painted = 1; }   /* elock held */
static int bk_skip(const VkCopyImageInfo2 *c) {
    if (c->regionCount != 1 || c->srcImage == c->dstImage) return 0;
    const VkImageCopy2 *r = c->pRegions; int skip = 0;
    pthread_mutex_lock(&elock);
    Obj *a = map_get(&images, (uint64_t)c->srcImage, 0), *b = map_get(&images, (uint64_t)c->dstImage, 0);
    if (a && b && a->w >= 512 && a->w == b->w && a->h == b->h && a->fmt == b->fmt && r->extent.width == a->w && r->extent.height == a->h && r->srcSubresource.aspectMask == VK_IMAGE_ASPECT_COLOR_BIT) {
        int as = (a->usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0, bs = (b->usage & VK_IMAGE_USAGE_SAMPLED_BIT) != 0, i;
        if (as && !bs) {                                   /* eye -> backup */
            int f = -1; for (i = 0; i < 4 && bk_t[i].bk != c->dstImage; i++) if (!bk_t[i].bk && f < 0) f = i;
            if (i == 4 && f >= 0) { i = f; memset(&bk_t[i], 0, sizeof bk_t[i]); bk_t[i].bk = c->dstImage; bk_t[i].painted = 1; }
            if (i < 4) {
                if (bk_t[i].eye != c->srcImage) { bk_t[i].eye = c->srcImage; bk_t[i].pairs = 0; }
                if (!bk_t[i].painted) bk_t[i].hold = 100;
                skip = bk_t[i].pairs >= 3 && !bk_t[i].hold && !bk_t[i].banned;
                if (bk_t[i].hold) bk_t[i].hold--;
                bk_t[i].valid = !skip;
            }
        } else if (!as && bs) {                            /* backup -> eye */
            for (i = 0; i < 4 && bk_t[i].bk != c->srcImage; i++) ;
            if (i < 4) {
                if (bk_t[i].eye == c->dstImage) { skip = !bk_t[i].valid; bk_t[i].pairs++; bk_t[i].painted = 0; }
                else { bk_t[i].banned = 1; host_log("vk13emu: an eye backup is used for something else; copies stay on"); }
            }
        }
    }
    pthread_mutex_unlock(&elock);
    return skip;
}
static void VKAPI_CALL e_copy_image2(VkCommandBuffer cb, const VkCopyImageInfo2 *c) {
    { extern int gd_recording(void); if (gd_recording()) host_log("gdcopy: %llx -> %llx %ux%u", (unsigned long long)c->srcImage, (unsigned long long)c->dstImage, c->pRegions[0].extent.width, c->pRegions[0].extent.height); }
    if (sk_on(1) && bk_skip(c)) { if (++sk_n[0] == 1) host_log("vk13emu: eye backups are left out from now on"); return; }
    ms_stale_l(c->dstImage);
    real_d.vkCmdCopyImage2(cb, c);
}
static void VKAPI_CALL e_blit_image2(VkCommandBuffer cb, const VkBlitImageInfo2 *c) {
    { extern int gd_recording(void); if (gd_recording()) host_log("gdblit: %llx -> %llx", (unsigned long long)c->srcImage, (unsigned long long)c->dstImage); }
    if (sk_on(2) && c->regionCount == 1 && c->srcImage != c->dstImage) {
        const VkImageBlit2 *r = c->pRegions; int hit = 0;
        pthread_mutex_lock(&elock);
        Obj *a = map_get(&images, (uint64_t)c->srcImage, 0), *b = map_get(&images, (uint64_t)c->dstImage, 0);
        /* same size, a centred cut of the eye stretched over the whole back buffer */
        if (a && b && a->w >= 512 && a->w == b->w && a->h == b->h) {
            int32_t x0 = r->srcOffsets[0].x, y0 = r->srcOffsets[0].y, x1 = r->srcOffsets[1].x, y1 = r->srcOffsets[1].y, w = (int32_t)a->w, h = (int32_t)a->h;
            hit = r->dstOffsets[0].x == 0 && r->dstOffsets[0].y == 0 && r->dstOffsets[1].x == w && r->dstOffsets[1].y == h && (x0 > 0 || y0 > 0) && abs(x0 - (w - x1)) <= 1 && abs(y0 - (h - y1)) <= 1;
        }
        pthread_mutex_unlock(&elock);
        if (hit) { if (++sk_n[1] == 1) host_log("vk13emu: the monitor window's picture is left out from now on"); return; }
    }
    ms_stale_l(c->dstImage);
    real_d.vkCmdBlitImage2(cb, c);
}
/* ---------------------------------------------------------------- real edge smoothing (test, L4D2_MSAA=2 or 4)
 * The eye pictures have one sample a pixel. With this on, every pass that draws an eye picture with depth goes into
 * our own multi-sample colour and depth pictures, and is resolved into the game's pictures at the end of the pass, so
 * whoever reads the game's pictures still finds a finished one. Ours stay valid from pass to pass. When something
 * else writes a game picture (a pass we do not take, a copy, a clear) ours is stale: passes that want to LOAD it are
 * drawn the old way until the next clear. Every pipeline gets a multi-sample twin, bound inside our passes. */
typedef struct { VkImage game, img; VkDeviceMemory mem; int valid, fresh; uint32_t nv; struct { VkFormat f; VkImageView v; } vw[4]; } MsImg;
#define MS_N 8
static MsImg ms_im[MS_N];
static uint64_t ms_cnt[4];   /* passes taken, passes refused as stale, binds without a twin, twins made */
static int ms_samples(void) {
    static int s = -1;
    if (s < 0) { const char *e = getenv("L4D2_MSAA"); s = e ? atoi(e) : 0; if (s != 2 && s != 4) s = 0; if (s) host_log("vk13emu: eye pictures drawn with %d samples a pixel (L4D2_MSAA)", s); }
    return s;
}
static MsImg *ms_get(VkImage game, const Obj *o, int depth) {   /* elock held */
    int f = -1;
    for (int i = 0; i < MS_N; i++) { if (ms_im[i].game == game) return ms_im[i].img ? &ms_im[i] : NULL; if (!ms_im[i].game && f < 0) f = i; }
    if (f < 0 || !gp_pd_set) return NULL;
    MsImg *m = &ms_im[f]; memset(m, 0, sizeof *m); m->game = game;   /* a failed try stays as img 0: not tried again */
    VkImageCreateInfo ci; memset(&ci, 0, sizeof ci); ci.sType = ST(IMAGE_CREATE_INFO);
    ci.imageType = VK_IMAGE_TYPE_2D; ci.format = o->fmt; ci.extent.width = o->w; ci.extent.height = o->h; ci.extent.depth = 1;
    ci.mipLevels = ci.arrayLayers = 1; ci.samples = (VkSampleCountFlagBits)ms_samples(); ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = depth ? VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT : VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    ci.flags = depth ? 0 : VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT;
    VkImage img = VK_NULL_HANDLE; VkDeviceMemory mem = VK_NULL_HANDLE;
    if (real_d.vkCreateImage(edev, &ci, NULL, &img) != VK_SUCCESS) { host_log("vk13emu: msaa: no %ux%u picture of format %d", o->w, o->h, o->fmt); return NULL; }
    VkMemoryRequirements mr; real_d.vkGetImageMemoryRequirements(edev, img, &mr);
    VkPhysicalDeviceMemoryProperties mp; real_i.vkGetPhysicalDeviceMemoryProperties(gp_pd_set, &mp);
    uint32_t type = 0;
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
    VkMemoryAllocateInfo ai = { ST(MEMORY_ALLOCATE_INFO), NULL, mr.size, type };
    if (real_d.vkAllocateMemory(edev, &ai, NULL, &mem) != VK_SUCCESS || real_d.vkBindImageMemory(edev, img, mem, 0) != VK_SUCCESS) {
        host_log("vk13emu: msaa: no memory for a %ux%u picture (%llu MB)", o->w, o->h, (unsigned long long)(mr.size >> 20));
        if (mem) real_d.vkFreeMemory(edev, mem, NULL);
        real_d.vkDestroyImage(edev, img, NULL); return NULL;
    }
    m->img = img; m->mem = mem; m->fresh = 1;
    host_log("vk13emu: msaa: %s picture %ux%u format %d, %llu MB", depth ? "depth" : "colour", o->w, o->h, o->fmt, (unsigned long long)(mr.size >> 20));
    return m;
}
static VkImageView ms_view(MsImg *m, VkFormat f) {   /* elock held */
    for (uint32_t i = 0; i < m->nv; i++) if (m->vw[i].f == f) return m->vw[i].v;
    if (m->nv == 4) return VK_NULL_HANDLE;
    VkImageViewCreateInfo vc; memset(&vc, 0, sizeof vc); vc.sType = ST(IMAGE_VIEW_CREATE_INFO);
    vc.image = m->img; vc.viewType = VK_IMAGE_VIEW_TYPE_2D; vc.format = f; vc.subresourceRange.levelCount = vc.subresourceRange.layerCount = 1;
    vc.subresourceRange.aspectMask = is_depth(f) || is_stencil(f) ? (is_depth(f) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (is_stencil(f) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0) : VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageView v = VK_NULL_HANDLE;
    if (real_d.vkCreateImageView(edev, &vc, NULL, &v) != VK_SUCCESS) return VK_NULL_HANDLE;
    m->vw[m->nv].f = f; m->vw[m->nv++].v = v;
    return v;
}
static void fb_forget_view(VkImageView v);
static void ms_forget(VkImage game) {   /* elock held; the game frees a picture (DXVK only frees what the GPU is done with) */
    for (int i = 0; i < MS_N; i++) if (ms_im[i].game == game) {
        for (uint32_t j = 0; j < ms_im[i].nv; j++) { fb_forget_view(ms_im[i].vw[j].v); real_d.vkDestroyImageView(edev, ms_im[i].vw[j].v, NULL); }
        if (ms_im[i].img) { real_d.vkDestroyImage(edev, ms_im[i].img, NULL); real_d.vkFreeMemory(edev, ms_im[i].mem, NULL); }
        memset(&ms_im[i], 0, sizeof ms_im[i]);
    }
}
static void ms_stale(VkImage game) { for (int i = 0; i < MS_N; i++) if (ms_im[i].game == game) ms_im[i].valid = 0; }   /* elock held */
static void ms_stale_l(VkImage game) { if (!ms_samples()) return; pthread_mutex_lock(&elock); ms_stale(game); pthread_mutex_unlock(&elock); }
/* pipeline -> its multi-sample twin */
typedef struct { uint64_t p; VkPipeline tw; } MsPipe;
static MsPipe *ms_pp; static unsigned ms_cap, ms_used; static pthread_mutex_t ms_mx = PTHREAD_MUTEX_INITIALIZER;
static MsPipe *ms_slot(uint64_t p, int make) {   /* ms_mx held */
    if (!ms_cap) { if (!make) return NULL; ms_cap = 4096; ms_pp = calloc(ms_cap, sizeof *ms_pp); }
    if (make && ms_used * 2 >= ms_cap) {
        MsPipe *old = ms_pp; unsigned oc = ms_cap; ms_cap *= 2; ms_pp = calloc(ms_cap, sizeof *ms_pp); ms_used = 0;
        for (unsigned i = 0; i < oc; i++) if (old[i].p > 1) { MsPipe *n = ms_slot(old[i].p, 1); n->tw = old[i].tw; }
        free(old);
    }
    unsigned i = (unsigned)((p * 0x9E3779B97F4A7C15ull) >> 40) & (ms_cap - 1); MsPipe *tomb = NULL;
    for (;; i = (i + 1) & (ms_cap - 1)) {
        if (ms_pp[i].p == p) return &ms_pp[i];
        if (ms_pp[i].p == 1 && !tomb) tomb = &ms_pp[i];
        if (!ms_pp[i].p) { if (!make) return NULL; MsPipe *n = tomb ? tomb : &ms_pp[i]; if (!tomb) ms_used++; n->p = p; n->tw = VK_NULL_HANDLE; return n; }
    }
}
static VkPipeline ms_twin(VkPipeline p) { pthread_mutex_lock(&ms_mx); MsPipe *s = ms_slot((uint64_t)p, 0); VkPipeline t = s ? s->tw : VK_NULL_HANDLE; pthread_mutex_unlock(&ms_mx); return t; }
static void VKAPI_CALL ms_destroy_pipeline(VkDevice d, VkPipeline p, const VkAllocationCallbacks *a) {
    pthread_mutex_lock(&ms_mx); MsPipe *s = p ? ms_slot((uint64_t)p, 0) : NULL; VkPipeline t = VK_NULL_HANDLE; if (s) { t = s->tw; s->p = 1; s->tw = VK_NULL_HANDLE; } pthread_mutex_unlock(&ms_mx);
    if (t) real_d.vkDestroyPipeline(d, t, NULL);
    real_d.vkDestroyPipeline(d, p, a);
}
/* DXVK records with one thread; what it bound last on which command buffer, and whether we are inside one of our passes */
static __thread VkCommandBuffer ms_cb; static __thread VkPipeline ms_asked; static __thread int ms_in, ms_nodraw, ms_twin_bound;
static void VKAPI_CALL ms_bind(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) {
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) {
        ms_cb = cb; ms_asked = p; ms_nodraw = 0; ms_twin_bound = 0;
        if (ms_in) {
            VkPipeline t = ms_twin(p);
            if (!t) { if (ms_cnt[2]++ < 8) host_log("vk13emu: msaa: a pipeline without a twin in an eye pass; its draws are left out"); ms_nodraw = 1; return; }
            p = t; ms_twin_bound = 1;
        }
    }
    real_d.vkCmdBindPipeline(cb, bp, p);
}
static void ms_pass(VkCommandBuffer cb, int ms) {   /* right after the pass has begun */
    ms_in = ms; ms_nodraw = 0;
    if (ms_cb != cb || !ms_asked) return;
    if (ms) {
        VkPipeline t = ms_twin(ms_asked);
        if (!t) { ms_nodraw = 1; return; }
        real_d.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, t); ms_twin_bound = 1;
    } else if (ms_twin_bound) { real_d.vkCmdBindPipeline(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, ms_asked); ms_twin_bound = 0; }
}
static PFN_vkCmdDrawIndexed ms_pdi; static PFN_vkCmdDrawIndirect ms_pdn; static PFN_vkCmdDrawIndexedIndirect ms_pdx;
static void VKAPI_CALL ms_di(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e) { if (!ms_nodraw) ms_pdi(cb, a, b, c, d, e); }
static void VKAPI_CALL ms_dn(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) { if (!ms_nodraw) ms_pdn(cb, b, o, n, s); }
static void VKAPI_CALL ms_dx(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, uint32_t n, uint32_t s) { if (!ms_nodraw) ms_pdx(cb, b, o, n, s); }
/* other writers of a game picture */
static PFN_vkCmdClearColorImage ms_pcc; static PFN_vkCmdClearDepthStencilImage ms_pcd; static PFN_vkCmdCopyImage ms_pci; static PFN_vkCmdBlitImage ms_pbi;
static PFN_vkCmdCopyBufferToImage ms_pbt; static PFN_vkCmdCopyBufferToImage2 ms_pbt2; static PFN_vkCmdResolveImage ms_pri; static PFN_vkCmdResolveImage2 ms_pri2;
static void VKAPI_CALL ms_cc(VkCommandBuffer cb, VkImage im, VkImageLayout l, const VkClearColorValue *c, uint32_t n, const VkImageSubresourceRange *r) { ms_stale_l(im); ms_pcc(cb, im, l, c, n, r); }
static void VKAPI_CALL ms_cd(VkCommandBuffer cb, VkImage im, VkImageLayout l, const VkClearDepthStencilValue *c, uint32_t n, const VkImageSubresourceRange *r) { ms_stale_l(im); ms_pcd(cb, im, l, c, n, r); }
static void VKAPI_CALL ms_ci(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageCopy *r) { ms_stale_l(d); ms_pci(cb, s, sl, d, dl, n, r); }
static void VKAPI_CALL ms_bi(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageBlit *r, VkFilter f) { ms_stale_l(d); ms_pbi(cb, s, sl, d, dl, n, r, f); }
static void VKAPI_CALL ms_bt(VkCommandBuffer cb, VkBuffer s, VkImage d, VkImageLayout dl, uint32_t n, const VkBufferImageCopy *r) { ms_stale_l(d); ms_pbt(cb, s, d, dl, n, r); }
static void VKAPI_CALL ms_bt2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *i) { ms_stale_l(i->dstImage); ms_pbt2(cb, i); }
static void VKAPI_CALL ms_ri(VkCommandBuffer cb, VkImage s, VkImageLayout sl, VkImage d, VkImageLayout dl, uint32_t n, const VkImageResolve *r) { ms_stale_l(d); ms_pri(cb, s, sl, d, dl, n, r); }
static void VKAPI_CALL ms_ri2(VkCommandBuffer cb, const VkResolveImageInfo2 *i) { ms_stale_l(i->dstImage); ms_pri2(cb, i); }
static void ms_wrap(VktDisp *d) {
    if (!ms_samples()) return;
#define MSW(f, w, s) if (d->f) { s = d->f; d->f = w; }
    d->vkCmdBindPipeline = ms_bind; d->vkDestroyPipeline = ms_destroy_pipeline;
    MSW(vkCmdDrawIndexed, ms_di, ms_pdi) MSW(vkCmdDrawIndirect, ms_dn, ms_pdn) MSW(vkCmdDrawIndexedIndirect, ms_dx, ms_pdx)
    MSW(vkCmdClearColorImage, ms_cc, ms_pcc) MSW(vkCmdClearDepthStencilImage, ms_cd, ms_pcd) MSW(vkCmdCopyImage, ms_ci, ms_pci) MSW(vkCmdBlitImage, ms_bi, ms_pbi)
    MSW(vkCmdCopyBufferToImage, ms_bt, ms_pbt) MSW(vkCmdCopyBufferToImage2, ms_bt2, ms_pbt2) MSW(vkCmdResolveImage, ms_ri, ms_pri) MSW(vkCmdResolveImage2, ms_ri2, ms_pri2)
#undef MSW
}

int ep_skip, ep_want;
static void VKAPI_CALL e_draw(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d) { if (dead_pass || ep_skip || ms_nodraw) return; real_d.vkCmdDraw(cb, a, b, c, d); }
static VkImage sc_img[32];
void vk13_swapchain_image(VkImage old, VkImage img) { for (int i = 0; i < 32; i++) if (sc_img[i] == old) { sc_img[i] = img; return; } }   /* vkthunk.c: the stand-in window's images */

/* ---------------------------------------------------------------- dynamic rendering */
static uint64_t passes;
VkImage vk13_dbg_img[2];   /* test, L4D2_SHOWRT: the outline code's full size and small work pictures */
static void VKAPI_CALL e_begin_rendering(VkCommandBuffer cb, const VkRenderingInfo *ri) {
    RpKey k; memset(&k, 0, sizeof k);
    VkImageView v[2 * MAXC + 2]; VkClearValue cv[2 * MAXC + 2]; uint32_t nv = 0;
    pthread_mutex_lock(&elock);
    k.ncol = ri->colorAttachmentCount < MAXC ? ri->colorAttachmentCount : MAXC;
    for (uint32_t i = 0; i < k.ncol; i++) {
        const VkRenderingAttachmentInfo *a = &ri->pColorAttachments[i];
        if (!a->imageView) continue;
        Obj o = view_info(a->imageView);
        k.cf[i] = o.fmt; k.cs[i] = o.samples; k.cload[i] = (uint8_t)a->loadOp; k.cstore[i] = (uint8_t)a->storeOp; k.clay[i] = a->imageLayout;
        v[nv] = a->imageView; cv[nv++] = a->clearValue;
        if (a->resolveMode != VK_RESOLVE_MODE_NONE && a->resolveImageView) {
            Obj ro = view_info(a->resolveImageView);
            k.rf[i] = ro.fmt; k.rlay[i] = a->resolveImageLayout;
            v[nv] = a->resolveImageView; memset(&cv[nv], 0, sizeof cv[nv]); nv++;
        }
    }
    const VkRenderingAttachmentInfo *da = ri->pDepthAttachment && ri->pDepthAttachment->imageView ? ri->pDepthAttachment : NULL;
    const VkRenderingAttachmentInfo *sa = ri->pStencilAttachment && ri->pStencilAttachment->imageView ? ri->pStencilAttachment : NULL;
    const VkRenderingAttachmentInfo *ds = da ? da : sa;
    if (ds) {
        Obj o = view_info(ds->imageView);
        k.df = o.fmt; k.ds = o.samples;
        /* an aspect without its own info keeps its contents */
        k.dload = da ? (uint8_t)da->loadOp : VK_ATTACHMENT_LOAD_OP_LOAD; k.dstore = da ? (uint8_t)da->storeOp : VK_ATTACHMENT_STORE_OP_STORE;
        k.sload = sa ? (uint8_t)sa->loadOp : (is_stencil(o.fmt) ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_DONT_CARE);
        k.sstore = sa ? (uint8_t)sa->storeOp : (is_stencil(o.fmt) ? VK_ATTACHMENT_STORE_OP_STORE : VK_ATTACHMENT_STORE_OP_DONT_CARE);
        k.dlay = da ? da->imageLayout : sa->imageLayout; k.slay = sa ? sa->imageLayout : k.dlay;
        VkClearValue c; memset(&c, 0, sizeof c);
        if (da) c.depthStencil.depth = da->clearValue.depthStencil.depth;
        if (sa) c.depthStencil.stencil = sa->clearValue.depthStencil.stencil;
        v[nv] = ds->imageView; cv[nv++] = c;
        const VkRenderingAttachmentInfo *rs = da && da->resolveMode && da->resolveImageView ? da : sa && sa->resolveMode && sa->resolveImageView ? sa : NULL;
        if (rs) {
            Obj ro = view_info(rs->resolveImageView);
            k.drf = ro.fmt; k.drlay = rs->resolveImageLayout; k.srlay = rs->resolveImageLayout;
            k.dmode = da && da->resolveImageView ? da->resolveMode : VK_RESOLVE_MODE_NONE;
            k.smode = sa && sa->resolveImageView ? sa->resolveMode : VK_RESOLVE_MODE_NONE;
            v[nv] = rs->resolveImageView; memset(&cv[nv], 0, sizeof cv[nv]); nv++;
        }
    }
    /* in-between pictures: which depth belongs to this eye (copied at the end of the frame, vr_xr_android.c) */
    if (ds && k.ncol && k.ds == VK_SAMPLE_COUNT_1_BIT && ri->pColorAttachments[0].imageView && k.dload == VK_ATTACHMENT_LOAD_OP_LOAD && (k.dstore == VK_ATTACHMENT_STORE_OP_STORE || k.dstore == 200)) {   /* 200 = STORE_OP_NONE cut to a byte. Not the overlay passes after the world: they have their own depth */
        extern void vrb_ws_depth(VkImage eye, VkImage depth, VkFormat f, uint32_t w, uint32_t h, VkImageLayout l) __attribute__((weak));
        if (vrb_ws_depth) {
            VkImage di = (VkImage)view_info(ds->imageView).img, ci = (VkImage)view_info(ri->pColorAttachments[0].imageView).img; Obj *o = map_get(&images, (uint64_t)di, 0);
            if (o) vrb_ws_depth(ci, di, o->fmt, o->w, o->h, k.dlay);
            extern void vrb_ws_pre(VkCommandBuffer cb, VkImage eye, VkImage depth) __attribute__((weak));
            if (o && vrb_ws_pre) vrb_ws_pre(cb, ci, di);
        }
    }
    /* which pass of an eye this is: 0 = the one that clears its depth, 1, 2 ... the ones after it (test: L4D2_SKIPEYEPASS=n draws nothing in pass n) */
    { extern int ep_skip, ep_want; static VkImage ep_d; static int ep_n; VkImage di = ds ? (VkImage)view_info(ds->imageView).img : 0;
      if (di && k.ncol && k.dload == VK_ATTACHMENT_LOAD_OP_CLEAR && k.df) { ep_d = di; ep_n = 0; } else if (di && di == ep_d) ep_n++;
      ep_skip = ep_want > 0 && di && di == ep_d && ep_n == ep_want; { extern void cl_begin(int n, int dl, int dst, uint32_t flags); cl_begin(di && di == ep_d ? ep_n : -1, k.dload, k.dstore, (uint32_t)ri->flags); } }
    { extern void cl_depth(VkImage d, int load, int store); cl_depth(ds ? (VkImage)view_info(ds->imageView).img : 0, k.dload, k.dstore); }
    dead_pass = 0;
    if (k.ncol && ri->pColorAttachments[0].imageView) {
        Obj o = view_info(ri->pColorAttachments[0].imageView); VkImage im = (VkImage)o.img;
        if (k.df && k.dload == VK_ATTACHMENT_LOAD_OP_CLEAR) bk_painted(im);
        if (!k.df && im) for (int i = 0; i < 32; i++) if (sc_img[i] == im) { dead_pass = sk_on(2); break; }
    }
    /* eye clear (2026-12-19): the pass that clears an eye picture's depth also loaded its old colour (the engine only
     * clears depth: sky + world cover every pixel in the same pass). A load = the whole old picture read from memory into
     * the chip's tiles; a clear is free. Cleared to black, so a spot the world does not cover is black, not junk.
     * Quiet bench 33.6 -> 35 pairs/s; pictures the same. L4D2_EYECLEAR=0 = load as the game asks (L4D2_RPTEST=1: dont-care, test) */
    /* ONLY the first such pass of an eye: the engine clears depth again before the held weapon (and the mod's hands),
     * and that pass must keep the world drawn before it. Each eye has its own picture, so: clear only when the previous
     * pass of this kind went into the OTHER eye's picture (L world, L weapon, R world, R weapon, L world ...). With one
     * picture for both eyes it never clears (safe). Copies out of the eye happen mid-eye too (glass, post effects): no use. */
    { static int ec_ = -1, rt_ = 0; static VkImage ec_last; if (ec_ < 0) { const char *e = getenv("L4D2_EYECLEAR"), *r = getenv("L4D2_RPTEST"); ec_ = !e || atoi(e); rt_ = r ? atoi(r) : 0; }
      uint32_t w0 = (uint32_t)(ri->renderArea.offset.x + (int32_t)ri->renderArea.extent.width), h0 = (uint32_t)(ri->renderArea.offset.y + (int32_t)ri->renderArea.extent.height);
      if (k.ncol && k.cf[0] && k.df && k.dload == VK_ATTACHMENT_LOAD_OP_CLEAR && k.cload[0] == VK_ATTACHMENT_LOAD_OP_LOAD && w0 >= 512 && h0 >= 512) {
          VkImage ci = (VkImage)view_info(ri->pColorAttachments[0].imageView).img; int first = ci != ec_last; ec_last = ci;
          if (first) { extern void vrb_ws_eyestart(VkCommandBuffer cb) __attribute__((weak)); if (vrb_ws_eyestart) vrb_ws_eyestart(cb); }   /* SpaceWarp: an eye starts */
          if (first && (rt_ & 1)) k.cload[0] = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
          else if (first && ec_) { k.cload[0] = VK_ATTACHMENT_LOAD_OP_CLEAR; memset(&cv[0], 0, sizeof cv[0]); cv[0].color.float32[3] = 1.0f; }
      }
      /* test, L4D2_RPTEST=2: full-size passes into a UNORM view (post effects) with read-only depth do not load the depth */
      if ((rt_ & 2) && k.ncol && k.cf[0] == VK_FORMAT_B8G8R8A8_UNORM && k.df && k.dstore == 200 && k.dload == VK_ATTACHMENT_LOAD_OP_LOAD && w0 >= 512 && h0 >= 512) {
          k.dload = VK_ATTACHMENT_LOAD_OP_DONT_CARE; if (is_stencil(k.df) && k.sload == VK_ATTACHMENT_LOAD_OP_LOAD) k.sload = VK_ATTACHMENT_LOAD_OP_DONT_CARE; }
    }
    /* real edge smoothing: an eye pass with depth goes into our multi-sample pictures (see ms_* above) */
    int ms = 0; VkImage ms_new[2] = { VK_NULL_HANDLE, VK_NULL_HANDLE };
    if (ms_samples()) {
        VkImage gc = k.ncol && ri->pColorAttachments[0].imageView ? (VkImage)view_info(ri->pColorAttachments[0].imageView).img : VK_NULL_HANDLE;
        VkImage gz = ds ? (VkImage)view_info(ds->imageView).img : VK_NULL_HANDLE;
        Obj *co = gc ? map_get(&images, (uint64_t)gc, 0) : NULL, *zo = gz ? map_get(&images, (uint64_t)gz, 0) : NULL;
        int zro = k.dstore == 200;   /* the pass only reads depth */
        if (k.ncol == 1 && co && zo && co->eye && k.cf[0] && k.cs[0] == VK_SAMPLE_COUNT_1_BIT && k.ds == VK_SAMPLE_COUNT_1_BIT && k.rf[0] == VK_FORMAT_UNDEFINED && k.drf == VK_FORMAT_UNDEFINED && nv == 2 &&
            co->w == zo->w && co->h == zo->h && ri->renderArea.offset.x == 0 && ri->renderArea.offset.y == 0 && ri->renderArea.extent.width == co->w && ri->renderArea.extent.height == co->h &&
            !(ri->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) && ri->layerCount <= 1) {
            MsImg *mc = ms_get(gc, co, 0), *mz = ms_get(gz, zo, 1);
            VkImageView vc_ = mc ? ms_view(mc, k.cf[0]) : VK_NULL_HANDLE, vz_ = mz ? ms_view(mz, k.df) : VK_NULL_HANDLE;
            int cok = k.cload[0] != VK_ATTACHMENT_LOAD_OP_LOAD || (mc && mc->valid);
            int zok = mz && (mz->valid || (k.dload != VK_ATTACHMENT_LOAD_OP_LOAD && (!is_stencil(k.df) || k.sload != VK_ATTACHMENT_LOAD_OP_LOAD)));
            if (vc_ && vz_ && cok && zok) {
                VkImageView gv = v[0], gzv = v[1]; VkClearValue zc = cv[1]; VkSampleCountFlagBits n = (VkSampleCountFlagBits)ms_samples();
                ms = 1;
                v[0] = vc_; v[1] = gv; memset(&cv[1], 0, sizeof cv[1]); v[2] = vz_; cv[2] = zc; nv = 3;
                k.cs[0] = n; k.rf[0] = k.cf[0]; k.rlay[0] = k.clay[0]; k.clay[0] = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                k.ds = n;
                if (!zro) {   /* depth was written: the game's depth picture gets sample 0 */
                    k.drf = k.df; k.drlay = k.dlay; k.srlay = k.slay; k.dmode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; k.smode = is_stencil(k.df) ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_NONE;
                    v[3] = gzv; memset(&cv[3], 0, sizeof cv[3]); nv = 4;
                }
                k.dlay = k.slay = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                mc->valid = k.cstore[0] != VK_ATTACHMENT_STORE_OP_DONT_CARE; mz->valid = k.dstore != VK_ATTACHMENT_STORE_OP_DONT_CARE;
                if (mc->fresh) { mc->fresh = 0; ms_new[0] = mc->img; } if (mz->fresh) { mz->fresh = 0; ms_new[1] = mz->img; }
                if (++ms_cnt[0] % 20000 == 1) host_log("vk13emu: msaa: %llu eye passes smoothed, %llu drawn the old way (stale), %llu binds without a twin, %llu twins", (unsigned long long)ms_cnt[0], (unsigned long long)ms_cnt[1], (unsigned long long)ms_cnt[2], (unsigned long long)ms_cnt[3]);
            } else if (vc_ && vz_) ms_cnt[1]++;
        }
        if (!ms) {
            for (uint32_t i = 0; i < k.ncol; i++) if (ri->pColorAttachments[i].imageView) ms_stale((VkImage)view_info(ri->pColorAttachments[i].imageView).img);
            if (gz && !zro) ms_stale(gz);
        }
    }
    VkRenderPass rp = rp_get(&k);
    uint32_t w = (uint32_t)(ri->renderArea.offset.x + (int32_t)ri->renderArea.extent.width);
    uint32_t h = (uint32_t)(ri->renderArea.offset.y + (int32_t)ri->renderArea.extent.height);
    VkFramebuffer fb = rp ? fb_get(rp, v, nv, w, h, ri->layerCount) : VK_NULL_HANDLE;
    pthread_mutex_unlock(&elock);
    if (!fb) return;
    VkRenderPassBeginInfo bi; memset(&bi, 0, sizeof bi); bi.sType = ST(RENDER_PASS_BEGIN_INFO);
    bi.renderPass = rp; bi.framebuffer = fb; bi.renderArea = ri->renderArea; bi.clearValueCount = nv; bi.pClearValues = cv;
    VkSubpassBeginInfo sbi = { ST(SUBPASS_BEGIN_INFO), NULL,
        (ri->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT) ? VK_SUBPASS_CONTENTS_SECONDARY_COMMAND_BUFFERS : VK_SUBPASS_CONTENTS_INLINE };
    void gp_pass_begin(VkCommandBuffer cb, const RpKey *k, uint32_t w, uint32_t h);
    extern VkImageView *gp_view_p; *gp_view_p = k.ncol ? v[0] : VK_NULL_HANDLE;
    gp_pass_begin(cb, &k, w, h);
    { void cl_pass(VkImageView v, uint32_t w, uint32_t h, int dl); cl_pass(k.ncol ? v[0] : VK_NULL_HANDLE, w, h, k.df ? k.dload : 9); }
    { void gd_pass_p(uint32_t w, uint32_t h, uint32_t f, uint32_t dl); gd_pass_p(w, h, k.ncol ? k.cf[0] : 0, k.df ? k.dload : 9); }
    if (k.ncol && ds) { extern VkImage vk13_dbg_img[2]; if (k.cload[0] == VK_ATTACHMENT_LOAD_OP_CLEAR && w > 900 && h > 900 && k.dstore != VK_ATTACHMENT_STORE_OP_STORE) vk13_dbg_img[0] = (VkImage)view_info(v[0]).img; else if (w < 400 && h < 400 && w > 200) vk13_dbg_img[1] = (VkImage)view_info(v[0]).img; }
    { extern int gd_recording(void); if (gd_recording()) host_log("gdpass: df %d col %llx depth %llx %ux%u dl %u dst %u sl %u sst %u clearS %u cl0 %u", (int)k.df, k.ncol ? (unsigned long long)view_info(v[0]).img : 0ull, ds ? (unsigned long long)view_info(ds->imageView).img : 0ull, w, h, k.dload, k.dstore, k.sload, k.sstore, sa ? sa->clearValue.depthStencil.stencil : 999u, k.ncol ? k.cload[0] : 9); }
    for (int i = 0; i < 2; i++) if (ms_new[i]) {   /* our new picture: into its drawing layout once */
        VkImageMemoryBarrier b; memset(&b, 0, sizeof b); b.sType = ST(IMAGE_MEMORY_BARRIER);
        b.dstAccessMask = i ? VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT : VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_UNDEFINED; b.newLayout = i ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED; b.image = ms_new[i];
        b.subresourceRange.aspectMask = i ? (is_depth(k.df) ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (is_stencil(k.df) ? VK_IMAGE_ASPECT_STENCIL_BIT : 0) : VK_IMAGE_ASPECT_COLOR_BIT;
        b.subresourceRange.levelCount = b.subresourceRange.layerCount = 1;
        real_d.vkCmdPipelineBarrier(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, i ? VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT : VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, 0, 0, NULL, 0, NULL, 1, &b);
    }
    real_d.vkCmdBeginRenderPass2(cb, &bi, &sbi);
    if (ms_samples()) ms_pass(cb, ms);
    /* test: L4D2_SCLEAR=1 clears the stencil once more by hand in every pass that asks for a stencil clear */
    { static int sc_ = -1; if (sc_ < 0) sc_ = getenv("L4D2_SCLEAR") != NULL; if (sc_ && ds && is_stencil(k.df) && k.sload == VK_ATTACHMENT_LOAD_OP_CLEAR && !(ri->flags & VK_RENDERING_CONTENTS_SECONDARY_COMMAND_BUFFERS_BIT)) { VkClearAttachment ca; memset(&ca, 0, sizeof ca); ca.aspectMask = VK_IMAGE_ASPECT_STENCIL_BIT; VkClearRect cr; memset(&cr, 0, sizeof cr); cr.rect = ri->renderArea; cr.layerCount = 1; real_d.vkCmdClearAttachments(cb, 1, &ca, 1, &cr); } }
    if (++passes == 1) host_log("vk13emu: first render pass (%u colours, depth format %d, %ux%u)", k.ncol, k.df, w, h);
}
static void VKAPI_CALL e_end_rendering(VkCommandBuffer cb) {
    VkSubpassEndInfo ei = { ST(SUBPASS_END_INFO), NULL };
    real_d.vkCmdEndRenderPass2(cb, &ei);
    ms_in = 0; ms_nodraw = 0;
    dead_pass = 0; { extern void cl_end(void); cl_end(); }
    void gp_pass_end(VkCommandBuffer cb);
    gp_pass_end(cb);
}

/* ---------------------------------------------------------------- GPU pass timer (L4D2_GPUPROF=1)
 * A timestamp before and after every render pass; every 5 s the log gets the GPU time per second
 * by kind of pass (size, formats, samples, load/store ops). Each command buffer gets a chunk of a
 * big query pool, reset at its begin; a chunk is read back when the ring comes round to it.
 * L4D2_GPUPROF=2 also lists single passes in order (start, length, gap before it, draws, target) every 5 s. */
#define GP_CHUNK 256
#define GP_NCHUNK 96
typedef struct { uint32_t w, h, ncol, cf, cs, cl, cst, df, ds, dl, dst; } GpMeta;
typedef struct { GpMeta m; double ms; uint32_t n; } GpStat;
typedef struct { VkCommandBuffer cb; uint32_t used, open; GpMeta meta[GP_CHUNK / 2]; uint32_t draws[GP_CHUNK / 2], verts[GP_CHUNK / 2]; uint64_t view[GP_CHUNK / 2]; } GpChunk;
static int gp_trace; static uint64_t gp_tbase, gp_tlast; static VkImageView gp_view;
static int gp_on = -1; static VkQueryPool gp_pool; static float gp_period = 1.0f;
#define gp_pd gp_pd_set
static GpChunk gp_ch[GP_NCHUNK]; static unsigned gp_next;
static GpStat gp_st[256]; static unsigned gp_nst; static double gp_t0; static uint64_t gp_lost;
static pthread_mutex_t gp_mx = PTHREAD_MUTEX_INITIALIZER;
static GpChunk *gp_of(VkCommandBuffer cb) {
    for (unsigned i = 0; i < GP_NCHUNK; i++) if (gp_ch[i].cb == cb) return &gp_ch[i];
    return NULL;
}
static void gp_harvest(GpChunk *c) {   /* gp_mx held */
    if (!c->used) return;
    uint64_t r[GP_CHUNK * 2];
    uint32_t idx = (uint32_t)(c - gp_ch) * GP_CHUNK;
    if (real_d.vkGetQueryPoolResults(edev, gp_pool, idx, c->used * 2, sizeof r, r, 2 * sizeof(uint64_t),
                                     VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT) < 0) { c->used = 0; return; }
    for (uint32_t p = 0; p < c->used; p++) {
        uint64_t t0 = r[4 * p], a0 = r[4 * p + 1], t1 = r[4 * p + 2], a1 = r[4 * p + 3];
        if (!a0 || !a1 || t1 < t0) { gp_lost++; continue; }
        double ms = (double)(t1 - t0) * gp_period * 1e-6;
        GpMeta *m = &c->meta[p]; unsigned s;
        if (gp_trace > 0) {
            if (!gp_tbase) gp_tbase = gp_tlast = t0;
            host_log("gputrace: @%8.2f %6.2f ms gap %5.2f  %4u draws %7u idx  %ux%u fmt %u cl%u st%u  ds %u cl%u st%u  view %llx cb %p", (double)(t0 - gp_tbase) * gp_period * 1e-6, ms,
                     ((double)t0 - (double)gp_tlast) * gp_period * 1e-6, c->draws[p], c->verts[p], m->w, m->h, m->cf, m->cl, m->cst, m->df, m->dl, m->dst, (unsigned long long)c->view[p], (void *)c);
            gp_tlast = t1; gp_trace--;
        }
        for (s = 0; s < gp_nst && memcmp(&gp_st[s].m, m, sizeof *m); s++) ;
        if (s == gp_nst) { if (gp_nst == 256) continue; gp_st[gp_nst].m = *m; gp_st[gp_nst].ms = 0; gp_st[gp_nst].n = 0; gp_nst++; }
        gp_st[s].ms += ms; gp_st[s].n++;
    }
    c->used = 0;
}
static int gp_cmp(const void *a, const void *b) { double d = ((const GpStat *)b)->ms - ((const GpStat *)a)->ms; return d > 0 ? 1 : d < 0 ? -1 : 0; }
static void gp_report(void) {   /* gp_mx held */
    double now = vrb_seconds(), dt = now - gp_t0;
    if (gp_t0 == 0) { gp_t0 = now; return; }
    if (dt < 5) return;
    qsort(gp_st, gp_nst, sizeof *gp_st, gp_cmp);
    double tot = 0; for (unsigned i = 0; i < gp_nst; i++) tot += gp_st[i].ms;
    host_log("gpuprof: %.1f ms GPU per second in render passes (%u kinds, %llu lost)", tot / dt, gp_nst, (unsigned long long)gp_lost);
    static const char *lo[] = { "load", "clear", "dontcare" }, *so[] = { "store", "dontcare" };
    for (unsigned i = 0; i < gp_nst && i < 16; i++) {
        GpMeta *m = &gp_st[i].m;
        host_log("gpuprof: %6.1f ms/s %5.1f passes/s  %ux%u col %u fmt %u x%u %s/%s  depth fmt %u x%u %s/%s",
                 gp_st[i].ms / dt, gp_st[i].n / dt, m->w, m->h, m->ncol, m->cf, m->cs,
                 m->ncol ? lo[m->cl < 3 ? m->cl : 2] : "-", m->ncol ? so[m->cst == 0 ? 0 : 1] : "-",
                 m->df, m->ds, m->df ? lo[m->dl < 3 ? m->dl : 2] : "-", m->df ? so[m->dst == 0 ? 0 : 1] : "-");
    }
    gp_nst = 0; gp_lost = 0; gp_t0 = now;
    { void dt_next(void); dt_next(); }
    if (gp_on > 1) { gp_trace = 70; gp_tbase = 0; }
}
static VkResult VKAPI_CALL e_begin_cb(VkCommandBuffer cb, const VkCommandBufferBeginInfo *bi) {
    VkResult r = real_d.vkBeginCommandBuffer(cb, bi);
    if (r != VK_SUCCESS || !gp_pool) return r;
    pthread_mutex_lock(&gp_mx);
    GpChunk *c = gp_of(cb);
    if (c) c->cb = VK_NULL_HANDLE;            /* re-recorded: drop its old chunk link (harvested later) */
    c = &gp_ch[gp_next++ % GP_NCHUNK];
    gp_harvest(c); gp_report();
    c->cb = cb; c->used = 0; c->open = 0;
    pthread_mutex_unlock(&gp_mx);
    int primary = !(bi->flags & VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT);
    if (primary) real_d.vkCmdResetQueryPool(cb, gp_pool, (uint32_t)(c - gp_ch) * GP_CHUNK, GP_CHUNK);
    void gd_tick_p(VkCommandBuffer cb, int primary); gd_tick_p(cb, primary);
    { void dt_begin_p(VkCommandBuffer cb); dt_begin_p(cb); }
    return r;
}
void gp_pass_begin(VkCommandBuffer cb, const RpKey *k, uint32_t w, uint32_t h) {
    if (!gp_pool) return;
    pthread_mutex_lock(&gp_mx);
    GpChunk *c = gp_of(cb);
    if (!c || c->used >= GP_CHUNK / 2) { pthread_mutex_unlock(&gp_mx); return; }
    GpMeta *m = &c->meta[c->used]; memset(m, 0, sizeof *m);
    m->w = w; m->h = h; m->ncol = k->ncol; m->cf = k->ncol ? k->cf[0] : 0; m->cs = k->ncol ? k->cs[0] : 0;
    m->cl = k->ncol ? k->cload[0] : 0; m->cst = k->ncol ? k->cstore[0] : 0;
    m->df = k->df; m->ds = k->ds; m->dl = k->dload; m->dst = k->dstore;
    c->draws[c->used] = c->verts[c->used] = 0; c->view[c->used] = (uint64_t)gp_view;
    uint32_t q = (uint32_t)(c - gp_ch) * GP_CHUNK + c->used * 2;
    c->open = 1;
    pthread_mutex_unlock(&gp_mx);
    real_d.vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, gp_pool, q);
}
void gp_pass_end(VkCommandBuffer cb) {
    if (!gp_pool) return;
    pthread_mutex_lock(&gp_mx);
    GpChunk *c = gp_of(cb);
    if (!c || !c->open) { pthread_mutex_unlock(&gp_mx); return; }
    uint32_t q = (uint32_t)(c - gp_ch) * GP_CHUNK + c->used * 2 + 1;
    c->used++; c->open = 0;
    pthread_mutex_unlock(&gp_mx);
    real_d.vkCmdWriteTimestamp(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, gp_pool, q);
}
VkImageView *gp_view_p = &gp_view;
/* L4D2_GPUDRAW=<presented frame>: pixels shaded by every single draw of the two frames after it. The passes
 * and draws are listed in recording order; "gpudraw sum" lines add up per pipeline. Needs L4D2_GPUPROF>0. */
extern uint64_t g_frames_presented;
#define GD_N 8192
typedef struct { VkCommandBuffer cb; VkPipeline pipe; uint32_t idx, inst, w, h, pass; int vpw, vph; } GdRec;
static VkQueryPool gd_pool; static GdRec *gd_rec; static uint32_t gd_n; static uint64_t gd_at; static int gd_state;   /* 0 off 1 wait 2 on 3 stopped 4 printed */
int gd_recording(void) { return gd_state == 2; }
static struct { VkCommandBuffer cb; VkPipeline p; int vw, vh; } gd_cur[64];
static struct { VkPipeline p; uint32_t fs_bytes; uint8_t blend, srcf, dstf, mask, kill, dwrite, dtest, dcmp; uint64_t fs; } *gd_pipe; static uint32_t gd_npipe;
static int gd_slot(VkCommandBuffer cb, int make) {
    int f = -1; for (int i = 0; i < 64; i++) { if (gd_cur[i].cb == cb) return i; if (!gd_cur[i].cb && f < 0) f = i; }
    if (!make) return -1;
    if (f < 0) f = (int)(gd_n % 64);
    gd_cur[f].cb = cb; gd_cur[f].p = 0; gd_cur[f].vw = gd_cur[f].vh = 0; return f;
}
static void gd_note_pipe(VkPipeline p, const VkGraphicsPipelineCreateInfo *ci) {
    if (!gd_at || !p) return;
    pthread_mutex_lock(&gp_mx);
    if (!gd_pipe) gd_pipe = calloc(8192, sizeof *gd_pipe);
    if (gd_npipe < 8192) {
        uint32_t k = gd_npipe++; gd_pipe[k].p = p;
        if (ci->pColorBlendState && ci->pColorBlendState->attachmentCount) { const VkPipelineColorBlendAttachmentState *b = ci->pColorBlendState->pAttachments; gd_pipe[k].blend = (uint8_t)b->blendEnable; gd_pipe[k].srcf = (uint8_t)b->srcColorBlendFactor; gd_pipe[k].dstf = (uint8_t)b->dstColorBlendFactor; gd_pipe[k].mask = (uint8_t)b->colorWriteMask; }
        if (ci->pDepthStencilState) { gd_pipe[k].dwrite = (uint8_t)ci->pDepthStencilState->depthWriteEnable; gd_pipe[k].dtest = (uint8_t)ci->pDepthStencilState->depthTestEnable; gd_pipe[k].dcmp = (uint8_t)ci->pDepthStencilState->depthCompareOp; }
        if (ci->pDepthStencilState && ci->pDepthStencilState->stencilTestEnable) { const VkStencilOpState *f = &ci->pDepthStencilState->front, *bk = &ci->pDepthStencilState->back; uint32_t nd = ci->pDynamicState ? ci->pDynamicState->dynamicStateCount : 0; char dy[200]; int q = 0; dy[0] = 0; for (uint32_t z = 0; z < nd && q < 180; z++) q += snprintf(dy + q, sizeof dy - q, " %u", (unsigned)ci->pDynamicState->pDynamicStates[z]);
            host_log("gdpipe %u: stencil front fail %u pass %u zfail %u cmp %u cmask %x wmask %x ref %u | back fail %u pass %u zfail %u cmp %u cmask %x wmask %x | dtest %u dcmp %u | dyn%s", k, f->failOp, f->passOp, f->depthFailOp, f->compareOp, f->compareMask, f->writeMask, f->reference, bk->failOp, bk->passOp, bk->depthFailOp, bk->compareOp, bk->compareMask, bk->writeMask, ci->pDepthStencilState->depthTestEnable, ci->pDepthStencilState->depthCompareOp, dy); }
        for (uint32_t j = 0; j < ci->stageCount; j++) if (ci->pStages[j].stage == VK_SHADER_STAGE_FRAGMENT_BIT)
            for (const Hdr *q = (const Hdr *)ci->pStages[j].pNext; q; q = q->pNext) if (q->sType == ST(SHADER_MODULE_CREATE_INFO)) {
                const VkShaderModuleCreateInfo *m = (const void *)q; gd_pipe[k].fs_bytes = (uint32_t)m->codeSize; uint64_t h = 1469598103934665603ull;
                for (size_t z = 0; z < m->codeSize / 4; z++) h = (h ^ m->pCode[z]) * 1099511628211ull;
                gd_pipe[k].fs = h;
                for (size_t z = 5; z < m->codeSize / 4 && m->pCode[z] >> 16; z += m->pCode[z] >> 16) { uint32_t o = m->pCode[z] & 0xFFFF; if (o == 252 || o == 4416 || o == 5380) gd_pipe[k].kill = 1; }
            }
    }
    pthread_mutex_unlock(&gp_mx);
}
static void gd_stats(VkPipeline p, const VkGraphicsPipelineCreateInfo *ci) {
    static int lines; if (!gd_at || !p || lines > 6000) return;
    char s[700]; int o = 0; uint64_t h = 1469598103934665603ull;
    for (uint32_t j = 0; j < ci->stageCount; j++) if (ci->pStages[j].stage == VK_SHADER_STAGE_FRAGMENT_BIT) {
        const VkSpecializationInfo *sp = ci->pStages[j].pSpecializationInfo;
        if (sp) { o += snprintf(s + o, sizeof s - o, " spec %u/%zuB:", sp->mapEntryCount, sp->dataSize);
            for (uint32_t k = 0; k < sp->mapEntryCount && o < 500; k++) { const VkSpecializationMapEntry *m = &sp->pMapEntries[k]; uint32_t v = 0; if (m->offset + 4 <= sp->dataSize) memcpy(&v, (const char *)sp->pData + m->offset, 4); o += snprintf(s + o, sizeof s - o, " %u=%x(%zu)", m->constantID, v, m->size); } }
        for (const Hdr *q = (const Hdr *)ci->pStages[j].pNext; q; q = q->pNext) if (q->sType == ST(SHADER_MODULE_CREATE_INFO)) {
            const VkShaderModuleCreateInfo *m = (const void *)q; for (size_t z = 0; z < m->codeSize / 4; z++) h = (h ^ m->pCode[z]) * 1099511628211ull;
#ifdef __ANDROID__
            const char *dir = "/sdcard/Android/data/com.l4d2vrport.left4dead2vr/files/spv"; mkdir(dir, 0777);
            char fn[160]; snprintf(fn, sizeof fn, "%s/%08x.spv", dir, (uint32_t)h); FILE *f = fopen(fn, "rb");
            if (f) fclose(f); else if ((f = fopen(fn, "wb"))) { fwrite(m->pCode, 1, m->codeSize, f); fclose(f); }
#endif
        }
    }
    if (!o) s[0] = 0;
    host_log("gpupipe %llx fs %08x%s", (unsigned long long)p, (uint32_t)h, s); lines++;
    static PFN_vkGetPipelineExecutablePropertiesKHR gp; static PFN_vkGetPipelineExecutableStatisticsKHR gs;
    if (!gd_exec || h == 1469598103934665603ull) return;   /* the driver crashes when asked about a pipeline without a fragment shader */
    if (!gp) { gp = (PFN_vkGetPipelineExecutablePropertiesKHR)real_d.vkGetDeviceProcAddr(edev, "vkGetPipelineExecutablePropertiesKHR"); gs = (PFN_vkGetPipelineExecutableStatisticsKHR)real_d.vkGetDeviceProcAddr(edev, "vkGetPipelineExecutableStatisticsKHR"); }
    if (!gp || !gs) return;
    VkPipelineInfoKHR pi = { VK_STRUCTURE_TYPE_PIPELINE_INFO_KHR, NULL, p }; VkPipelineExecutablePropertiesKHR ep[8]; uint32_t n = 8;
    for (int i = 0; i < 8; i++) { ep[i].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_PROPERTIES_KHR; ep[i].pNext = NULL; }
    if (gp(edev, &pi, &n, ep) < 0) return;
    if (n > 2) n = 2;   /* vertex, fragment; asking about a third one crashes the driver */
    for (uint32_t i = 0; i < n; i++) {
        VkPipelineExecutableInfoKHR ei = { VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_INFO_KHR, NULL, p, i }; static VkPipelineExecutableStatisticKHR st[64]; uint32_t k = 64;
        for (int z = 0; z < 64; z++) { st[z].sType = VK_STRUCTURE_TYPE_PIPELINE_EXECUTABLE_STATISTIC_KHR; st[z].pNext = NULL; }
        if (gs(edev, &ei, &k, st) < 0) continue;
        char b[1800]; int q = 0; b[0] = 0;
        for (uint32_t z = 0; z < k && q < 1700; z++) { if (st[z].format == VK_PIPELINE_EXECUTABLE_STATISTIC_FORMAT_FLOAT64_KHR) q += snprintf(b + q, sizeof b - q, " %.40s=%g;", st[z].name, st[z].value.f64); else q += snprintf(b + q, sizeof b - q, " %.40s=%lld;", st[z].name, (long long)st[z].value.u64); }
        host_log("gpupipe   %s (subgroup %u):%s", ep[i].name, ep[i].subgroupSize, b); lines++;
    }
}
static void gd_pass(uint32_t w, uint32_t h, uint32_t fmt, uint32_t dl) {
    if (gd_state != 2) return;
    pthread_mutex_lock(&gp_mx); if (gd_n < GD_N) { GdRec *g = &gd_rec[gd_n]; memset(g, 0, sizeof *g); g->pass = 1; g->w = w; g->h = h; g->idx = fmt; g->inst = dl; gd_n++; } pthread_mutex_unlock(&gp_mx);
}
static int gd_begin(VkCommandBuffer cb, uint32_t n, uint32_t inst) {
    int q = -1; if (gd_state != 2) return q;
    pthread_mutex_lock(&gp_mx);
    if (gd_n < GD_N) { q = (int)gd_n++; GdRec *g = &gd_rec[q]; memset(g, 0, sizeof *g); int s = gd_slot(cb, 0); g->cb = cb; g->pipe = s >= 0 ? gd_cur[s].p : 0; if (s >= 0) { g->vpw = gd_cur[s].vw; g->vph = gd_cur[s].vh; } g->idx = n; g->inst = inst; }
    pthread_mutex_unlock(&gp_mx);
    if (q >= 0) real_d.vkCmdBeginQuery(cb, gd_pool, (uint32_t)q, 0);
    return q;
}
static void gd_end(VkCommandBuffer cb, int q) { if (q >= 0) real_d.vkCmdEndQuery(cb, gd_pool, (uint32_t)q); }
static void VKAPI_CALL gd_bind(VkCommandBuffer cb, VkPipelineBindPoint bp, VkPipeline p) {
    if (bp == VK_PIPELINE_BIND_POINT_GRAPHICS) { pthread_mutex_lock(&gp_mx); gd_cur[gd_slot(cb, 1)].p = p; pthread_mutex_unlock(&gp_mx); }
    real_d.vkCmdBindPipeline(cb, bp, p);
}
static int gd_sumcmp(const void *a, const void *b) { uint64_t x = ((const uint64_t *)a)[1], y = ((const uint64_t *)b)[1]; return x < y ? 1 : x > y ? -1 : 0; }
static void gd_tick(VkCommandBuffer cb, int primary) {
    if (gd_state == 1 && primary && g_frames_presented >= gd_at) { real_d.vkCmdResetQueryPool(cb, gd_pool, 0, GD_N); gd_n = 0; gd_state = 2; host_log("gpudraw: recording from frame %llu", (unsigned long long)g_frames_presented); }
    else if (gd_state == 2 && g_frames_presented >= gd_at + 3) gd_state = 3;
    else if (gd_state == 3 && g_frames_presented >= gd_at + 12) {
        gd_state = 4;
        static uint64_t sum[8192][3]; uint32_t ns = 0; uint64_t all = 0;
        for (uint32_t i = 0; i < gd_n; i++) {
            GdRec *g = &gd_rec[i];
            if (g->pass) { host_log("gpudraw: PASS %ux%u fmt %u depthload %u", g->w, g->h, g->idx, g->inst); continue; }
            uint64_t v[4] = { 0 }; VkResult r = real_d.vkGetQueryPoolResults(edev, gd_pool, i, 1, sizeof v, v, sizeof v, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
            uint32_t k; for (k = 0; k < gd_npipe && gd_pipe[k].p != g->pipe; k++) ;
            int has = k < gd_npipe; all += v[2];
            host_log("gpudraw: %4u %9llu px  %7u idx x%u  %6llu tris  pipe %u fs %08x %5uB kill %d blend %d %d/%d mask %x dw %d%s", i, (unsigned long long)v[2], g->idx, g->inst, (unsigned long long)v[1], k,
                     has ? (uint32_t)gd_pipe[k].fs : 0, has ? gd_pipe[k].fs_bytes : 0, has ? gd_pipe[k].kill : 0, has ? gd_pipe[k].blend : 0, has ? gd_pipe[k].srcf : 0, has ? gd_pipe[k].dstf : 0, has ? gd_pipe[k].mask : 0, has ? gd_pipe[k].dwrite : 0, r || !v[3] ? " (no result)" : "");
            uint32_t s; for (s = 0; s < ns && sum[s][0] != k; s++) ;
            if (s == ns) { ns++; sum[s][0] = k; }
            sum[s][1] += v[2]; sum[s][2]++;
        }
        qsort(sum, ns, sizeof sum[0], gd_sumcmp);
        host_log("gpudraw: %.1f Mpixel in %u entries", all / 1e6, gd_n);
        for (uint32_t s = 0; s < ns && s < 30; s++) host_log("gpudraw sum: pipe %llu  %.2f Mpixel in %llu draws", (unsigned long long)sum[s][0], sum[s][1] / 1e6, (unsigned long long)sum[s][2]);
    }
}
void gd_tick_p(VkCommandBuffer cb, int primary) { gd_tick(cb, primary); }
void gd_pass_p(uint32_t w, uint32_t h, uint32_t f, uint32_t dl) { gd_pass(w, h, f, dl); }
/* test: the stencil settings of the recorded frames, in command order (gdst lines) */
static void VKAPI_CALL gd_sref(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t v) { if (gd_state == 2) host_log("gdst: ref %u (face %u)", v, f); real_d.vkCmdSetStencilReference(cb, f, v); }
static void VKAPI_CALL gd_scm(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t v) { if (gd_state == 2) host_log("gdst: cmpmask %x (face %u)", v, f); real_d.vkCmdSetStencilCompareMask(cb, f, v); }
static void VKAPI_CALL gd_swm(VkCommandBuffer cb, VkStencilFaceFlags f, uint32_t v) { if (gd_state == 2) host_log("gdst: writemask %x (face %u)", v, f); real_d.vkCmdSetStencilWriteMask(cb, f, v); }
static void VKAPI_CALL gd_sop(VkCommandBuffer cb, VkStencilFaceFlags f, VkStencilOp a, VkStencilOp b2, VkStencilOp c2, VkCompareOp o) { if (gd_state == 2) host_log("gdst: op fail %u pass %u zfail %u cmp %u (face %u)", a, b2, c2, o, f); real_d.vkCmdSetStencilOp(cb, f, a, b2, c2, o); }
static void VKAPI_CALL gd_sen(VkCommandBuffer cb, VkBool32 e) { if (gd_state == 2) host_log("gdst: enable %u", e); real_d.vkCmdSetStencilTestEnable(cb, e); }
static void VKAPI_CALL gd_clr(VkCommandBuffer cb, uint32_t n, const VkClearAttachment *a, uint32_t rn, const VkClearRect *r) { if (gd_state == 2) for (uint32_t i = 0; i < n; i++) host_log("gdst: clear aspect %x depth %g stencil %u rect %d,%d %ux%u", a[i].aspectMask, (a[i].aspectMask & 6) ? a[i].clearValue.depthStencil.depth : -1.0, (a[i].aspectMask & 6) ? a[i].clearValue.depthStencil.stencil : 0, rn ? r[0].rect.offset.x : 0, rn ? r[0].rect.offset.y : 0, rn ? r[0].rect.extent.width : 0, rn ? r[0].rect.extent.height : 0); real_d.vkCmdClearAttachments(cb, n, a, rn, r); }
static void gd_init(VktDisp *d) {
    const char *e = getenv("L4D2_GPUDRAW"); if (!e || !atoi(e) || !gp_pool) return;
    VkQueryPoolCreateInfo qi; memset(&qi, 0, sizeof qi); qi.sType = ST(QUERY_POOL_CREATE_INFO); qi.queryType = VK_QUERY_TYPE_PIPELINE_STATISTICS; qi.queryCount = GD_N;
    qi.pipelineStatistics = VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT | VK_QUERY_PIPELINE_STATISTIC_CLIPPING_PRIMITIVES_BIT | VK_QUERY_PIPELINE_STATISTIC_FRAGMENT_SHADER_INVOCATIONS_BIT;
    if (real_d.vkCreateQueryPool(edev, &qi, NULL, &gd_pool) != VK_SUCCESS) { host_log("gpudraw: no statistics queries"); return; }
    gd_rec = calloc(GD_N, sizeof *gd_rec); gd_at = (uint64_t)atoi(e); gd_state = 1;
    d->vkCmdBindPipeline = gd_bind;
    if (real_d.vkCmdSetStencilOp && real_d.vkCmdSetStencilTestEnable) { d->vkCmdSetStencilReference = gd_sref; d->vkCmdSetStencilCompareMask = gd_scm; d->vkCmdSetStencilWriteMask = gd_swm; d->vkCmdSetStencilOp = gd_sop; d->vkCmdSetStencilTestEnable = gd_sen; }
    d->vkCmdClearAttachments = gd_clr;
}
static void gp_count(VkCommandBuffer cb, uint32_t n) {
    pthread_mutex_lock(&gp_mx); GpChunk *c = gp_of(cb);
    if (c && c->open) { c->draws[c->used]++; c->verts[c->used] += n; }
    pthread_mutex_unlock(&gp_mx);
}
static void VKAPI_CALL gp_draw(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d) { if (dead_pass) return;   gp_count(cb, a); int q = gd_begin(cb, a, b); real_d.vkCmdDraw(cb, a, b, c, d); gd_end(cb, q); }
/* L4D2_DRAWTEST (needs GPUPROF>1), what a draw costs: 1 = tiny scissor (no pixels), 2 = no indexed draws, 3 = one triangle per draw */
static int dt_mode; static uint32_t dt_fs[32]; static int dt_nfs; static int dt_at = -1;   /* 4 = leave out the draws of one shader (L4D2_DRAWSKIP=hash,hash,..; needs GPUDRAW), the next one every 5 s */
static int dt_skip(VkCommandBuffer cb) {
    if (dt_at < 0 || dt_at >= dt_nfs) return 0;
    int hit = 0; pthread_mutex_lock(&gp_mx); int c = gd_slot(cb, 0);
    if (c >= 0) for (uint32_t k = 0; k < gd_npipe; k++) if (gd_pipe[k].p == gd_cur[c].p) { hit = (uint32_t)gd_pipe[k].fs == dt_fs[dt_at]; break; }
    pthread_mutex_unlock(&gp_mx); return hit;
}
static uint32_t dt_cnt[64];
/* 6 = sky part of a pass (from a first draw without blending and depth writes to the next depth clear) cut to the top
 * L4D2_DRAWSKIP percent (hex list, the next one every 5 s; 64 = all of it, 0 = none) */
static uint8_t dt_sk[64]; static VkRect2D dt_sc[64]; static uint64_t dt_seen, dt_clears;
static void dt_put(VkCommandBuffer cb, int c) {
    VkRect2D r = dt_sc[c]; if (!r.extent.width) return;
    if (dt_sk[c] == 1 && dt_at >= 0 && dt_at < dt_nfs) r.extent.height = r.extent.height * dt_fs[dt_at] / 100;
    real_d.vkCmdSetScissorWithCount(cb, 1, &r);
}
static int dt_sky(VkCommandBuffer cb) {
    pthread_mutex_lock(&gp_mx); int c = gd_slot(cb, 1), skip = 0, was = dt_sk[c];
    if (!dt_cnt[c]++) { dt_sk[c] = 0; for (uint32_t k = 0; k < gd_npipe; k++) if (gd_pipe[k].p == gd_cur[c].p) { dt_sk[c] = !gd_pipe[k].dwrite && !gd_pipe[k].blend; break; } if (dt_sk[c]) dt_seen++; }
    int now = dt_sk[c]; skip = now == 1 && dt_at >= 0 && dt_at < dt_nfs && !dt_fs[dt_at];
    pthread_mutex_unlock(&gp_mx);
    if (now == 1 && was != 1 && !skip) dt_put(cb, c);
    return skip;
}
static void VKAPI_CALL dt_scissor6(VkCommandBuffer cb, uint32_t n, const VkRect2D *r) {
    pthread_mutex_lock(&gp_mx); int c = gd_slot(cb, 1); dt_sc[c] = r[0]; pthread_mutex_unlock(&gp_mx);
    if (n == 1 && dt_sk[c] == 1) dt_put(cb, c); else real_d.vkCmdSetScissorWithCount(cb, n, r);
}
static void VKAPI_CALL dt_clear6(VkCommandBuffer cb, uint32_t n, const VkClearAttachment *a, uint32_t rn, const VkClearRect *r) {
    real_d.vkCmdClearAttachments(cb, n, a, rn, r);
    for (uint32_t i = 0; i < n; i++) if (a[i].aspectMask & VK_IMAGE_ASPECT_DEPTH_BIT) { pthread_mutex_lock(&gp_mx); int c = gd_slot(cb, 1), was = dt_sk[c]; dt_sk[c] = 2; dt_clears++; pthread_mutex_unlock(&gp_mx); if (was == 1) dt_put(cb, c); }
}
static int dt_over(VkCommandBuffer cb) {   /* 5 = only the first N draws of every command buffer, N from L4D2_DRAWSKIP (hex) */
    if (dt_at < 0 || dt_at >= dt_nfs) return 0;
    pthread_mutex_lock(&gp_mx); int c = gd_slot(cb, 1); uint32_t k = dt_cnt[c]++; pthread_mutex_unlock(&gp_mx);
    return k >= dt_fs[dt_at];
}
static void dt_begin(VkCommandBuffer cb) { if (dt_mode < 5) return; pthread_mutex_lock(&gp_mx); int c = gd_slot(cb, 1); dt_cnt[c] = 0; dt_sk[c] = 0; dt_sc[c].extent.width = 0; pthread_mutex_unlock(&gp_mx); }
void dt_begin_p(VkCommandBuffer cb) { dt_begin(cb); }
void dt_next(void) {
    if (!dt_nfs) return;
    if (++dt_at > dt_nfs) dt_at = 0;
    if (dt_mode == 6) host_log("drawskip: %llu sky parts, %llu depth clears inside passes so far", (unsigned long long)dt_seen, (unsigned long long)dt_clears);
    if (dt_at < dt_nfs) host_log("drawskip: now without %08x", dt_fs[dt_at]); else host_log("drawskip: now everything");
}
static void VKAPI_CALL dt_scissor(VkCommandBuffer cb, uint32_t n, const VkRect2D *r) {
    VkRect2D t[16]; if (n > 16) n = 16;
    for (uint32_t i = 0; i < n; i++) { t[i] = r[i]; t[i].extent.width = t[i].extent.height = 8; }
    real_d.vkCmdSetScissorWithCount(cb, n, t);
}
static void VKAPI_CALL gp_drawi(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e) {
    if (dt_mode == 2 || (dt_mode == 4 && dt_skip(cb)) || (dt_mode == 5 && dt_over(cb))) return;
    if (dt_mode == 3 && a > 3) a = 3;
    if (dt_mode == 6 && dt_sky(cb)) return;
    gp_count(cb, a); int q = gd_begin(cb, a, b); real_d.vkCmdDrawIndexed(cb, a, b, c, d, e); gd_end(cb, q); }
/* L4D2_COPYLOG=<presented frame>: every image copy, blit and resolve of the three frames after it, in order with the passes */
static uint64_t cl_at;
static int cl_on(void) { return cl_at && g_frames_presented >= cl_at && g_frames_presented < cl_at + 3; }
static void VKAPI_CALL cl_copy(VkCommandBuffer cb, const VkCopyImageInfo2 *i) {
    if (cl_on()) host_log("copylog: f%llu copy %llx -> %llx %ux%u aspect %x (%u regions) cb %p", (unsigned long long)g_frames_presented, (unsigned long long)i->srcImage, (unsigned long long)i->dstImage, i->pRegions[0].extent.width, i->pRegions[0].extent.height, i->pRegions[0].srcSubresource.aspectMask, i->regionCount, (void *)cb);
    e_copy_image2(cb, i);
}
static void VKAPI_CALL cl_blit(VkCommandBuffer cb, const VkBlitImageInfo2 *i) {
    /* L4D2_NOGLASS=1 (measuring only, glass looks wrong): the picture behind glass and water is not copied */
    static int ng = -1; if (ng < 0) { const char *e = getenv("L4D2_NOGLASS"); ng = e && atoi(e); }
    if (ng && i->pRegions[0].dstOffsets[1].x == 1024 && i->pRegions[0].dstOffsets[1].y == 1024) return;
    if (cl_on()) host_log("copylog: f%llu blit %llx -> %llx %dx%d to %dx%d cb %p", (unsigned long long)g_frames_presented, (unsigned long long)i->srcImage, (unsigned long long)i->dstImage, i->pRegions[0].srcOffsets[1].x, i->pRegions[0].srcOffsets[1].y, i->pRegions[0].dstOffsets[1].x, i->pRegions[0].dstOffsets[1].y, (void *)cb);
    e_blit_image2(cb, i);
}
static void VKAPI_CALL cl_barrier(VkCommandBuffer cb, const VkDependencyInfo *i) {
    if (cl_on()) {
        host_log("copylog: f%llu barrier %u mem %u buf %u img flags %x", (unsigned long long)g_frames_presented, i->memoryBarrierCount, i->bufferMemoryBarrierCount, i->imageMemoryBarrierCount, i->dependencyFlags);
        for (uint32_t k = 0; k < i->memoryBarrierCount; k++) host_log("copylog:   mem %llx/%llx -> %llx/%llx", (unsigned long long)i->pMemoryBarriers[k].srcStageMask, (unsigned long long)i->pMemoryBarriers[k].srcAccessMask, (unsigned long long)i->pMemoryBarriers[k].dstStageMask, (unsigned long long)i->pMemoryBarriers[k].dstAccessMask);
        for (uint32_t k = 0; k < i->imageMemoryBarrierCount; k++) host_log("copylog:   img %llx %d -> %d aspect %x", (unsigned long long)i->pImageMemoryBarriers[k].image, i->pImageMemoryBarriers[k].oldLayout, i->pImageMemoryBarriers[k].newLayout, i->pImageMemoryBarriers[k].subresourceRange.aspectMask);
    }
    real_d.vkCmdPipelineBarrier2(cb, i);
}
static uint64_t cl_cnt, cl_vtx; static int cl_open;
static uint64_t cl_c0, cl_v0;
void cl_begin(int n, int dl, int dst, uint32_t flags) { if (cl_on()) { host_log("copylog: BEGIN eye pass %d, depth load %d store %d, flags %x", n, dl, dst, flags); cl_c0 = cl_cnt; cl_v0 = cl_vtx; } }
void cl_end(void) { if (cl_on()) host_log("copylog: END after %llu draws, %llu corners", (unsigned long long)(cl_cnt - cl_c0), (unsigned long long)(cl_vtx - cl_v0)); }
void cl_draw(uint32_t n) { if (cl_open) { cl_cnt++; cl_vtx += n; } }
void cl_depth(VkImage d, int load, int store) {
    if (cl_open) { host_log("copylog:    %llu draws, %llu corners", (unsigned long long)cl_cnt, (unsigned long long)cl_vtx); cl_open = 0; }
    if (!cl_on()) return;
    cl_cnt = cl_vtx = 0; cl_open = 1; host_log("copylog:   depth %llx load %d store %d", (unsigned long long)d, load, store);
}
void cl_pass(VkImageView v, uint32_t w, uint32_t h, int dl) {
    if (!cl_on()) return;
    pthread_mutex_lock(&elock); Obj *o = map_get(&views, (uint64_t)v, 0); uint64_t im = o ? o->img : 0; pthread_mutex_unlock(&elock);
    host_log("copylog: f%llu pass %ux%u into %llx depth load %d", (unsigned long long)g_frames_presented, w, h, (unsigned long long)im, dl);
}
static PFN_vkCmdDraw cl_pd; static PFN_vkCmdDrawIndexed cl_pi; static PFN_vkCmdClearAttachments cl_pc;
static void VKAPI_CALL cl_dr(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, uint32_t d) { cl_draw(a); cl_pd(cb, a, b, c, d); }
static void VKAPI_CALL cl_di(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e) { cl_draw(a); cl_pi(cb, a, b, c, d, e); }
static void VKAPI_CALL cl_ca(VkCommandBuffer cb, uint32_t n, const VkClearAttachment *a, uint32_t rn, const VkClearRect *r) {
    if (cl_open) host_log("copylog:    after %llu draws: clear aspect %x rect %d,%d %ux%u depth %.3f", (unsigned long long)cl_cnt, a[0].aspectMask, r[0].rect.offset.x, r[0].rect.offset.y, r[0].rect.extent.width, r[0].rect.extent.height, a[0].clearValue.depthStencil.depth);
    cl_pc(cb, n, a, rn, r);
}
static PFN_vkCmdSetViewportWithCount cl_pv;
static void VKAPI_CALL cl_vp(VkCommandBuffer cb, uint32_t n, const VkViewport *v) {
    if (cl_on() && n) host_log("copylog:    after %llu draws: viewport %.0f,%.0f %.0fx%.0f depth %.3f..%.3f", (unsigned long long)cl_cnt, v->x, v->y, v->width, v->height, v->minDepth, v->maxDepth);
    cl_pv(cb, n, v);
}
static PFN_vkCmdDrawIndexed ep_pi;
static void VKAPI_CALL ep_di(VkCommandBuffer cb, uint32_t a, uint32_t b, uint32_t c, int32_t d, uint32_t e) { if (!ep_skip) ep_pi(cb, a, b, c, d, e); }
static void cl_wrap(VktDisp *d) { { const char *e = getenv("L4D2_SKIPEYEPASS"); ep_want = e ? atoi(e) : 0; if (ep_want) { ep_pi = d->vkCmdDrawIndexed; d->vkCmdDrawIndexed = ep_di; } }
    if (!cl_at) return; cl_pv = d->vkCmdSetViewportWithCount; d->vkCmdSetViewportWithCount = cl_vp; cl_pd = d->vkCmdDraw; d->vkCmdDraw = cl_dr; cl_pi = d->vkCmdDrawIndexed; d->vkCmdDrawIndexed = cl_di; cl_pc = d->vkCmdClearAttachments; d->vkCmdClearAttachments = cl_ca; }
/* COPYLOG: the transfer commands that end a render pass (what splits an eye into many passes) */
static PFN_vkCmdCopyBuffer2 cx_cb2; static PFN_vkCmdCopyBuffer cx_cb; static PFN_vkCmdCopyBufferToImage2 cx_bi2; static PFN_vkCmdUpdateBuffer cx_ub;
static PFN_vkCmdFillBuffer cx_fb; static PFN_vkCmdResetQueryPool cx_rq; static PFN_vkCmdCopyQueryPoolResults cx_cq; static PFN_vkCmdClearColorImage cx_cc; static PFN_vkCmdClearDepthStencilImage cx_cd;
static void VKAPI_CALL cx_copybuf2(VkCommandBuffer cb, const VkCopyBufferInfo2 *i) { if (cl_on()) host_log("copylog: f%llu copybuffer %llx -> %llx %u regions, first %llu bytes", (unsigned long long)g_frames_presented, (unsigned long long)i->srcBuffer, (unsigned long long)i->dstBuffer, i->regionCount, (unsigned long long)(i->regionCount ? i->pRegions[0].size : 0)); cx_cb2(cb, i); }
static void VKAPI_CALL cx_copybuf(VkCommandBuffer cb, VkBuffer s, VkBuffer d, uint32_t n, const VkBufferCopy *r) { if (cl_on()) host_log("copylog: f%llu copybuffer1 %llx -> %llx %u regions, first %llu bytes", (unsigned long long)g_frames_presented, (unsigned long long)s, (unsigned long long)d, n, (unsigned long long)(n ? r[0].size : 0)); cx_cb(cb, s, d, n, r); }
static void VKAPI_CALL cx_bufimg2(VkCommandBuffer cb, const VkCopyBufferToImageInfo2 *i) { if (cl_on()) host_log("copylog: f%llu buffer->image %llx %ux%u", (unsigned long long)g_frames_presented, (unsigned long long)i->dstImage, i->regionCount ? i->pRegions[0].imageExtent.width : 0, i->regionCount ? i->pRegions[0].imageExtent.height : 0); cx_bi2(cb, i); }
static void VKAPI_CALL cx_update(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize n, const void *p) { if (cl_on()) host_log("copylog: f%llu updatebuffer %llx +%llu %llu bytes", (unsigned long long)g_frames_presented, (unsigned long long)b, (unsigned long long)o, (unsigned long long)n); cx_ub(cb, b, o, n, p); }
static void VKAPI_CALL cx_fill(VkCommandBuffer cb, VkBuffer b, VkDeviceSize o, VkDeviceSize n, uint32_t v) { if (cl_on()) host_log("copylog: f%llu fillbuffer %llx +%llu %llu bytes", (unsigned long long)g_frames_presented, (unsigned long long)b, (unsigned long long)o, (unsigned long long)n); cx_fb(cb, b, o, n, v); }
static void VKAPI_CALL cx_resetq(VkCommandBuffer cb, VkQueryPool q, uint32_t f, uint32_t n) { if (cl_on() && q != gp_pool) host_log("copylog: f%llu resetquery %llx %u+%u", (unsigned long long)g_frames_presented, (unsigned long long)q, f, n); cx_rq(cb, q, f, n); }
static void VKAPI_CALL cx_copyq(VkCommandBuffer cb, VkQueryPool q, uint32_t f, uint32_t n, VkBuffer b, VkDeviceSize o, VkDeviceSize s, VkQueryResultFlags fl) { if (cl_on()) host_log("copylog: f%llu copyquery %llx %u+%u", (unsigned long long)g_frames_presented, (unsigned long long)q, f, n); cx_cq(cb, q, f, n, b, o, s, fl); }
static void VKAPI_CALL cx_clearc(VkCommandBuffer cb, VkImage im, VkImageLayout l, const VkClearColorValue *c, uint32_t n, const VkImageSubresourceRange *r) { if (cl_on()) host_log("copylog: f%llu clearcolorimage %llx", (unsigned long long)g_frames_presented, (unsigned long long)im); cx_cc(cb, im, l, c, n, r); }
static void VKAPI_CALL cx_cleard(VkCommandBuffer cb, VkImage im, VkImageLayout l, const VkClearDepthStencilValue *c, uint32_t n, const VkImageSubresourceRange *r) { if (cl_on()) host_log("copylog: f%llu cleardepthimage %llx", (unsigned long long)g_frames_presented, (unsigned long long)im); cx_cd(cb, im, l, c, n, r); }
static void cx_wrap(VktDisp *d) {
#define CXW(f, w, s) if (d->f) { s = d->f; d->f = w; }
    CXW(vkCmdCopyBuffer2, cx_copybuf2, cx_cb2) CXW(vkCmdCopyBuffer, cx_copybuf, cx_cb) CXW(vkCmdCopyBufferToImage2, cx_bufimg2, cx_bi2) CXW(vkCmdUpdateBuffer, cx_update, cx_ub)
    CXW(vkCmdFillBuffer, cx_fill, cx_fb) CXW(vkCmdResetQueryPool, cx_resetq, cx_rq) CXW(vkCmdCopyQueryPoolResults, cx_copyq, cx_cq) CXW(vkCmdClearColorImage, cx_clearc, cx_cc) CXW(vkCmdClearDepthStencilImage, cx_cleard, cx_cd)
#undef CXW
}
static void gp_init(VktDisp *d) {
    { const char *e = getenv("L4D2_COPYLOG"); cl_at = e ? (uint64_t)atoi(e) : 0; if (cl_at) { d->vkCmdCopyImage2 = cl_copy; d->vkCmdBlitImage2 = cl_blit; if (real_d.vkCmdPipelineBarrier2) d->vkCmdPipelineBarrier2 = cl_barrier; cx_wrap(d); } }
    const char *e = getenv("L4D2_GPUPROF"); gp_on = e ? atoi(e) : 0;
    if (!gp_on || !real_d.vkCreateQueryPool || !real_d.vkCmdWriteTimestamp || !gp_pd) return;
    VkPhysicalDeviceProperties pp; real_i.vkGetPhysicalDeviceProperties(gp_pd, &pp);
    gp_period = pp.limits.timestampPeriod > 0 ? pp.limits.timestampPeriod : 1.0f;
    VkQueryPoolCreateInfo qi; memset(&qi, 0, sizeof qi); qi.sType = ST(QUERY_POOL_CREATE_INFO);
    qi.queryType = VK_QUERY_TYPE_TIMESTAMP; qi.queryCount = GP_CHUNK * GP_NCHUNK;
    if (real_d.vkCreateQueryPool(edev, &qi, NULL, &gp_pool) != VK_SUCCESS) { gp_pool = VK_NULL_HANDLE; return; }
    d->vkBeginCommandBuffer = e_begin_cb;
    gd_init(d);
    if (gp_on > 1 || gd_state) { d->vkCmdDraw = gp_draw; d->vkCmdDrawIndexed = gp_drawi; }
    { const char *t = getenv("L4D2_DRAWTEST"); dt_mode = t ? atoi(t) : 0;
      const char *f = getenv("L4D2_DRAWSKIP"); while (dt_mode >= 4 && f && *f && dt_nfs < 32) { char *e2; dt_fs[dt_nfs++] = (uint32_t)strtoul(f, &e2, 16); f = *e2 ? e2 + 1 : e2; } if (dt_mode == 1) d->vkCmdSetScissorWithCount = dt_scissor; if (dt_mode == 6) { d->vkCmdSetScissorWithCount = dt_scissor6; d->vkCmdClearAttachments = dt_clear6; } if (dt_mode) host_log("gpuprof: draw test %d", dt_mode); }
    host_log("gpuprof: on (timestamp period %.2f ns, %u queries)", gp_period, GP_CHUNK * GP_NCHUNK);
}

/* pixel shaders in half precision where that cannot be seen (vk_relax.c); L4D2_RELAX=0/1/2 */
uint32_t *vk_relax(const uint32_t *w, size_t bytes, size_t *outbytes, int mode);
static int relax_mode(void) { static int m = -1; if (m < 0) { const char *e = getenv("L4D2_RELAX"); m = e ? atoi(e) : 0; } return m; }
static VkResult VKAPI_CALL e_create_module(VkDevice d, const VkShaderModuleCreateInfo *ci, const VkAllocationCallbacks *a, VkShaderModule *out) {
    size_t nb = 0; uint32_t *q = relax_mode() ? vk_relax(ci->pCode, ci->codeSize, &nb, relax_mode()) : NULL;
    if (!q) return real_d.vkCreateShaderModule(d, ci, a, out);
    VkShaderModuleCreateInfo c2 = *ci; c2.pCode = q; c2.codeSize = nb;
    VkResult r = real_d.vkCreateShaderModule(d, &c2, a, out); free(q);
    return r;
}
/* Every pixel shader of DXVK ends with an alpha test behind a specialization constant. With the test set to
 * "always" the discard in it can never run, but the driver may still count the shader as one that discards
 * pixels (no early depth writes, no hidden pixel removal). Take that discard out. L4D2_NOKILL=1; no gain measured (2026-12-17), so off. */
static int nokill_on(void) { static int m = -1; if (m < 0) { const char *e = getenv("L4D2_NOKILL"); m = e ? atoi(e) : 0; } return m; }
static uint32_t *nokill(const uint32_t *w, size_t bytes) {
    size_t n = bytes / 4, last = 0;
    for (size_t i = 5; i < n; i += w[i] >> 16) { if (!(w[i] >> 16)) return NULL; if ((w[i] & 0xFFFF) == 5380) last = i; }
    /* the alpha test's own: demote; branch K; label K; branch S; label S */
    size_t i = last; if (!i || i + 9 > n) return NULL;
    if (w[i + 1] != (2u << 16 | 249) || w[i + 3] != (2u << 16 | 248) || w[i + 4] != w[i + 2] || w[i + 5] != (2u << 16 | 249) || w[i + 7] != (2u << 16 | 248) || w[i + 8] != w[i + 6]) return NULL;
    uint32_t *q = malloc(bytes); if (!q) return NULL;
    memcpy(q, w, bytes); q[i] = 1u << 16;   /* OpNop */
    return q;
}
static int alpha_always(const VkSpecializationInfo *sp) {
    if (sp) for (uint32_t k = 0; k < sp->mapEntryCount; k++) { const VkSpecializationMapEntry *m = &sp->pMapEntries[k];
        if (m->constantID == 1 && m->size == 4 && m->offset + 4 <= sp->dataSize) { uint32_t v; memcpy(&v, (const char *)sp->pData + m->offset, 4); return (v >> 21 & 7) == VK_COMPARE_OP_ALWAYS; } }
    return 0;
}
/* A pipeline cache kept on disk (DXVK here keeps none, so every start compiled every pipeline again: in a horde
 * two driver threads spent ~11 s of CPU per 12 s in the shader compiler, on the fast cores the game needs).
 * File: $DXVK_STATE_CACHE_PATH/pipelines.vkcache, saved by a low-priority thread when new pipelines were made
 * and none for 3 s. The driver checks the header itself (another driver version: the data is ignored).
 * L4D2_PIPECACHE=0 = off (as before). */
static VkPipelineCache pc_disk; static int pc_state;   /* 0 not tried, 1 on, -1 off */
static volatile unsigned pc_made, pc_saved_at; static volatile double pc_last_t, pc_ms;
static char pc_path[512];
#include <stdio.h>
#include <time.h>
#include <unistd.h>
static double pc_now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }
static void pc_save(VkDevice d) {
    size_t n = 0;
    if (real_d.vkGetPipelineCacheData(d, pc_disk, &n, NULL) != VK_SUCCESS || !n) return;
    void *b = malloc(n); if (!b) return;
    if (real_d.vkGetPipelineCacheData(d, pc_disk, &n, b) == VK_SUCCESS) {
        char tmp[540]; snprintf(tmp, sizeof tmp, "%s.tmp", pc_path);
        FILE *f = fopen(tmp, "wb");
        if (f) { size_t w = fwrite(b, 1, n, f); int ok = fclose(f) == 0 && w == n;
                 if (ok && rename(tmp, pc_path) == 0) host_log("pipecache: saved %u KB (%u pipelines made this run)", (unsigned)(n >> 10), pc_made);
                 else remove(tmp); }
    }
    free(b);
}
static void *pc_saver(void *arg) {
    VkDevice d = (VkDevice)arg;
#if defined(__ANDROID__) || defined(__linux__)
    nice(10);
#endif
    for (;;) {
        sleep(5);
        unsigned m = pc_made;
        if (m != pc_saved_at && pc_now() - pc_last_t > 3.0) { pc_saved_at = m; pc_save(d); }
    }
    return NULL;
}
static VkPipelineCache pc_get(VkDevice d) {
    if (pc_state) return pc_state > 0 ? pc_disk : VK_NULL_HANDLE;
    pthread_mutex_lock(&elock);
    if (!pc_state) {
        const char *e = getenv("L4D2_PIPECACHE"), *dir = getenv("DXVK_STATE_CACHE_PATH");
        pc_state = -1;
        if ((!e || atoi(e)) && dir && *dir && real_d.vkCreatePipelineCache && real_d.vkGetPipelineCacheData) {
            snprintf(pc_path, sizeof pc_path, "%s/pipelines.vkcache", dir);
            void *b = NULL; size_t n = 0; FILE *f = fopen(pc_path, "rb");
            if (f) { if (fseek(f, 0, SEEK_END) == 0) { long l = ftell(f); if (l > 0 && fseek(f, 0, SEEK_SET) == 0 && (b = malloc((size_t)l)) && fread(b, 1, (size_t)l, f) == (size_t)l) n = (size_t)l; } fclose(f); }
            VkPipelineCacheCreateInfo ci = { VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, NULL, 0, n, n ? b : NULL };
            VkResult r = real_d.vkCreatePipelineCache(d, &ci, NULL, &pc_disk);
            if (r != VK_SUCCESS && n) { ci.initialDataSize = 0; ci.pInitialData = NULL; r = real_d.vkCreatePipelineCache(d, &ci, NULL, &pc_disk); }
            free(b);
            if (r == VK_SUCCESS) { pthread_t t; pc_state = 1; pc_last_t = pc_now();
                if (pthread_create(&t, NULL, pc_saver, d) == 0) pthread_detach(t);
                host_log("pipecache: %s, %u KB read", pc_path, (unsigned)(n >> 10)); }
            else host_log("pipecache: vkCreatePipelineCache failed %d", (int)r);
        }
    }
    pthread_mutex_unlock(&elock);
    return pc_state > 0 ? pc_disk : VK_NULL_HANDLE;
}
/* pipelines made for dynamic rendering: a render pass with the same formats and samples */
static VkResult VKAPI_CALL e_create_gfx(VkDevice d, VkPipelineCache pc, uint32_t n, const VkGraphicsPipelineCreateInfo *ci,
                                        const VkAllocationCallbacks *a, VkPipeline *out) {
    VkGraphicsPipelineCreateInfo *c2 = vkt_alloc(sizeof *c2 * (n ? n : 1));
    memcpy(c2, ci, sizeof *c2 * n);
    uint32_t *tmp[64]; unsigned ntmp = 0;
    if (relax_mode()) for (uint32_t i = 0; i < n; i++) {   /* shader code chained straight to the stage */
        VkPipelineShaderStageCreateInfo *st = vkt_alloc(sizeof *st * (c2[i].stageCount + 1)); memcpy(st, c2[i].pStages, sizeof *st * c2[i].stageCount);
        for (uint32_t j = 0; j < c2[i].stageCount; j++) {
            if (st[j].stage != VK_SHADER_STAGE_FRAGMENT_BIT || st[j].module) continue;
            const VkShaderModuleCreateInfo *mi = NULL;
            for (const Hdr *q = (const Hdr *)st[j].pNext; q; q = q->pNext) if (q->sType == ST(SHADER_MODULE_CREATE_INFO)) mi = (const void *)q;
            size_t nb = 0; uint32_t *q = mi && ntmp < 64 ? vk_relax(mi->pCode, mi->codeSize, &nb, relax_mode()) : NULL;
            if (!q) continue;
            tmp[ntmp++] = q; VkShaderModuleCreateInfo *m2 = (VkShaderModuleCreateInfo *)mi;   /* the thunk's own copy */
            m2->pCode = q; m2->codeSize = nb;
        }
        c2[i].pStages = st;
    }
    VkShaderModule tmod[64]; unsigned ntmod = 0;
    if (nokill_on()) for (uint32_t i = 0; i < n; i++) for (uint32_t j = 0; j < c2[i].stageCount; j++) {
        const VkPipelineShaderStageCreateInfo *st = &c2[i].pStages[j];
        if (st->stage != VK_SHADER_STAGE_FRAGMENT_BIT || ntmod >= 64 || !alpha_always(st->pSpecializationInfo)) continue;
        for (const Hdr *q = (const Hdr *)st->pNext; q; q = q->pNext) if (q->sType == ST(SHADER_MODULE_CREATE_INFO)) {
            VkShaderModuleCreateInfo m = *(const VkShaderModuleCreateInfo *)q; m.pNext = NULL; uint32_t *nw = nokill(m.pCode, m.codeSize);
            static unsigned yes, no;
            if (nw) {
                m.pCode = nw; VkShaderModule mod = VK_NULL_HANDLE;
                if (real_d.vkCreateShaderModule(d, &m, NULL, &mod) == VK_SUCCESS) {
                    VkPipelineShaderStageCreateInfo *s2 = vkt_alloc(sizeof *s2 * c2[i].stageCount); memcpy(s2, c2[i].pStages, sizeof *s2 * c2[i].stageCount);
                    s2[j].module = mod; s2[j].pNext = NULL; c2[i].pStages = s2; tmod[ntmod++] = mod; yes++;
                }
                free(nw);
            } else no++;
            if ((yes + no) % 50 == 1) host_log("vk13emu: dead alpha test taken out of %u pixel shaders (%u have none)", yes, no);
            break;
        }
    }
    RpKey *keys = vkt_alloc(sizeof *keys * (n ? n : 1)); uint8_t *haskey = vkt_alloc(n ? n : 1); memset(haskey, 0, n ? n : 1);
    for (uint32_t i = 0; i < n; i++) {
        if (c2[i].renderPass) continue;
        const VkPipelineRenderingCreateInfo *pr = NULL;
        Hdr *prev = (Hdr *)&c2[i];
        /* copy the chain head so the caller's structs are not changed */
        for (Hdr *q = (Hdr *)c2[i].pNext; q; prev = q, q = q->pNext)
            if (q->sType == ST(PIPELINE_RENDERING_CREATE_INFO)) { pr = (const void *)q; break; }
        (void)prev;
        VkSampleCountFlagBits s = c2[i].pMultisampleState ? c2[i].pMultisampleState->rasterizationSamples : VK_SAMPLE_COUNT_1_BIT;
        RpKey k; memset(&k, 0, sizeof k);
        if (pr) {
            k.ncol = pr->colorAttachmentCount < MAXC ? pr->colorAttachmentCount : MAXC;
            for (uint32_t j = 0; j < k.ncol; j++) {
                k.cf[j] = pr->pColorAttachmentFormats ? pr->pColorAttachmentFormats[j] : VK_FORMAT_UNDEFINED;
                k.cs[j] = s; k.clay[j] = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
                k.cload[j] = VK_ATTACHMENT_LOAD_OP_LOAD; k.cstore[j] = VK_ATTACHMENT_STORE_OP_STORE;
            }
            VkFormat df = pr->depthAttachmentFormat != VK_FORMAT_UNDEFINED ? pr->depthAttachmentFormat : pr->stencilAttachmentFormat;
            if (df != VK_FORMAT_UNDEFINED) {
                k.df = df; k.ds = s; k.dlay = k.slay = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
                k.dload = k.sload = VK_ATTACHMENT_LOAD_OP_LOAD; k.dstore = k.sstore = VK_ATTACHMENT_STORE_OP_STORE;
            }
        }
        pthread_mutex_lock(&elock);
        c2[i].renderPass = rp_get(&k);
        pthread_mutex_unlock(&elock);
        c2[i].subpass = 0;
        memcpy(&keys[i], &k, sizeof k); haskey[i] = 1;
    }
    if (gd_exec) for (uint32_t i = 0; i < n; i++) if (c2[i].stageCount > 1) c2[i].flags |= VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR;
    int fs_ = 0; for (uint32_t i = 0; i < n; i++) for (uint32_t j = 0; j < c2[i].stageCount; j++) if (c2[i].pStages[j].stage == VK_SHADER_STAGE_FRAGMENT_BIT) fs_ = 1;
    if (gd_exec) { pc = VK_NULL_HANDLE; if (!fs_) for (uint32_t i = 0; i < n; i++) c2[i].flags &= ~VK_PIPELINE_CREATE_CAPTURE_STATISTICS_BIT_KHR; }
    /* test: L4D2_NOSTENCIL=1 switches the stencil test off in every pipeline */
    VkPipelineDepthStencilStateCreateInfo nst[8]; { static int ns_ = -1; if (ns_ < 0) ns_ = getenv("L4D2_NOSTENCIL") != NULL; if (ns_) for (uint32_t i = 0; i < n && i < 8; i++) if (c2[i].pDepthStencilState && c2[i].pDepthStencilState->stencilTestEnable) { nst[i] = *c2[i].pDepthStencilState; nst[i].stencilTestEnable = 0; c2[i].pDepthStencilState = &nst[i]; } }
    /* test: L4D2_HALOMASK=hex is the compare mask of the outline's last step (the game uses fa) */
    { static int hm_ = -2; if (hm_ == -2) { const char *e = getenv("L4D2_HALOMASK"); hm_ = e ? (int)strtoul(e, NULL, 16) : -1; } if (hm_ >= 0) for (uint32_t i = 0; i < n && i < 8; i++) if (c2[i].pDepthStencilState && c2[i].pDepthStencilState->stencilTestEnable && c2[i].pDepthStencilState->front.compareMask == 0xfa) { nst[i] = *c2[i].pDepthStencilState; nst[i].front.compareMask = nst[i].back.compareMask = (uint32_t)hm_; c2[i].pDepthStencilState = &nst[i]; } }
    if (!gd_exec) { VkPipelineCache dc = pc_get(d); if (dc) pc = dc; }
    double t0_ = pc_now();
    VkResult vr = real_d.vkCreateGraphicsPipelines(d, pc, n, c2, a, out);
    { double t1_ = pc_now(); pc_last_t = t1_; pc_ms += (t1_ - t0_) * 1000.0;
      unsigned m_ = __atomic_add_fetch(&pc_made, n, __ATOMIC_RELAXED);
      if (m_ % 100 < n) host_log("pipecache: %u pipelines made, %.1f ms each on average", m_, pc_ms / m_); }
    if (vr == VK_SUCCESS) for (uint32_t i = 0; i < n; i++) { gd_note_pipe(out[i], &c2[i]); if (gd_at) { pthread_mutex_lock(&gp_mx); gd_stats(out[i], &c2[i]); pthread_mutex_unlock(&gp_mx); } }
    /* real edge smoothing: a multi-sample twin of every pipeline that can draw into one colour + depth (ms_* above) */
    if (vr == VK_SUCCESS && ms_samples()) for (uint32_t i = 0; i < n; i++) {
        RpKey k; if (!haskey[i]) continue; memcpy(&k, &keys[i], sizeof k);
        VkSampleCountFlagBits s1 = c2[i].pMultisampleState ? c2[i].pMultisampleState->rasterizationSamples : VK_SAMPLE_COUNT_1_BIT, sn = (VkSampleCountFlagBits)ms_samples();
        if (s1 != VK_SAMPLE_COUNT_1_BIT || k.ncol > 1 || (!k.ncol && !k.df)) continue;
        if (k.ncol == 1 && k.cf[0]) { k.cs[0] = sn; k.rf[0] = k.cf[0]; k.rlay[0] = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; }
        if (k.df) { k.ds = sn; k.drf = k.df; k.drlay = k.srlay = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL; k.dmode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT; k.smode = is_stencil(k.df) ? VK_RESOLVE_MODE_SAMPLE_ZERO_BIT : VK_RESOLVE_MODE_NONE; }
        VkGraphicsPipelineCreateInfo c3 = c2[i]; VkPipelineMultisampleStateCreateInfo m3;
        if (c2[i].pMultisampleState) m3 = *c2[i].pMultisampleState; else { memset(&m3, 0, sizeof m3); m3.sType = ST(PIPELINE_MULTISAMPLE_STATE_CREATE_INFO); }
        m3.rasterizationSamples = sn; m3.pSampleMask = NULL; m3.sampleShadingEnable = VK_FALSE; c3.pMultisampleState = &m3;
        pthread_mutex_lock(&elock); c3.renderPass = rp_get(&k); pthread_mutex_unlock(&elock);
        VkPipeline tw = VK_NULL_HANDLE;
        if (c3.renderPass && real_d.vkCreateGraphicsPipelines(d, pc, 1, &c3, NULL, &tw) == VK_SUCCESS && tw) {
            pthread_mutex_lock(&ms_mx); ms_slot((uint64_t)out[i], 1)->tw = tw; pthread_mutex_unlock(&ms_mx); __atomic_add_fetch(&ms_cnt[3], 1, __ATOMIC_RELAXED);
        } else host_log("vk13emu: msaa: a twin pipeline could not be made");
    }
    while (ntmp) free(tmp[--ntmp]);
    while (ntmod) real_d.vkDestroyShaderModule(d, tmod[--ntmod], NULL);
    return vr;
}

/* ---------------------------------------------------------------- maintenance4 */
static void VKAPI_CALL e_dev_buf_req(VkDevice d, const VkDeviceBufferMemoryRequirements *i, VkMemoryRequirements2 *r) {
    VkBuffer b = VK_NULL_HANDLE;
    VkResult cr = real_d.vkCreateBuffer(d, i->pCreateInfo, NULL, &b);
    static int said;
    if (cr != VK_SUCCESS) {
        if (said++ < 8) {
            host_log("vk13emu: buffer requirements: vkCreateBuffer failed %d (size %llu, usage %x, flags %x, sharing %d, %u families)", (int)cr,
                     (unsigned long long)i->pCreateInfo->size, i->pCreateInfo->usage, i->pCreateInfo->flags, (int)i->pCreateInfo->sharingMode, i->pCreateInfo->queueFamilyIndexCount);
            for (const VkBaseInStructure *q = i->pCreateInfo->pNext; q; q = q->pNext) host_log("  chain: sType %d", (int)q->sType);
        }
        memset(&r->memoryRequirements, 0, sizeof r->memoryRequirements); return;
    }
    VkBufferMemoryRequirementsInfo2 bi = { ST(BUFFER_MEMORY_REQUIREMENTS_INFO_2), NULL, b };
    real_d.vkGetBufferMemoryRequirements2(d, &bi, r);
    if (said < 12) { said++; host_log("vk13emu: buffer requirements: usage %x -> size %llu, types %x", i->pCreateInfo->usage,
                                      (unsigned long long)r->memoryRequirements.size, r->memoryRequirements.memoryTypeBits); }
    real_d.vkDestroyBuffer(d, b, NULL);
}
static void VKAPI_CALL e_dev_img_req(VkDevice d, const VkDeviceImageMemoryRequirements *i, VkMemoryRequirements2 *r) {
    VkImage im = VK_NULL_HANDLE;
    if (real_d.vkCreateImage(d, i->pCreateInfo, NULL, &im) != VK_SUCCESS) { memset(&r->memoryRequirements, 0, sizeof r->memoryRequirements); return; }
    VkImagePlaneMemoryRequirementsInfo pl = { ST(IMAGE_PLANE_MEMORY_REQUIREMENTS_INFO), NULL, i->planeAspect };
    VkImageMemoryRequirementsInfo2 ii = { ST(IMAGE_MEMORY_REQUIREMENTS_INFO_2), (i->pCreateInfo->flags & VK_IMAGE_CREATE_DISJOINT_BIT) ? &pl : NULL, im };
    real_d.vkGetImageMemoryRequirements2(d, &ii, r);
    real_d.vkDestroyImage(d, im, NULL);
}

void vk13emu_device(VktDisp *d, VkDevice dev) {
    memcpy(&real_d, d, sizeof real_d); edev = dev;
    d->vkCreateImage = e_create_image;
    d->vkDestroyImage = e_destroy_image;
    d->vkCreateImageView = e_create_view;
    d->vkDestroyImageView = e_destroy_view;
    d->vkCmdBeginRendering = e_begin_rendering;
    d->vkCmdEndRendering = e_end_rendering;
    d->vkCreateGraphicsPipelines = e_create_gfx;
    if (real_d.vkCmdCopyImage2) d->vkCmdCopyImage2 = e_copy_image2;
    if (real_d.vkCmdBlitImage2) d->vkCmdBlitImage2 = e_blit_image2;
    d->vkCmdDraw = e_draw;
    d->vkCreateShaderModule = e_create_module;
    d->vkCreateSampler = e_create_sampler;   /* always (until 2026-12 only with L4D2_GPUPROF, so L4D2_ANISO never worked in real play) */
    d->vkGetDeviceBufferMemoryRequirements = e_dev_buf_req;
    d->vkGetDeviceImageMemoryRequirements = e_dev_img_req;
    ms_wrap(d); gp_init(d); cl_wrap(d);
    if (!real_d.vkCmdBeginRenderPass2 || !real_d.vkCreateRenderPass2)
        host_log("vk13emu: the driver has no vkCreateRenderPass2/vkCmdBeginRenderPass2 (VK_KHR_create_renderpass2): dynamic rendering cannot work");
    host_log("vk13emu: device commands patched (dynamic rendering through render passes)");
}
