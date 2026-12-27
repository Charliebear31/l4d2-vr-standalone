/* L4D2_WARP=4, the steady loop: a thread of its own sends a picture every headset frame (36 a second, the headset makes
 * the other 36; or 72 a second by itself without L4D2_STEADY_SYNTH=1, the normal way: the headset's own pictures bent
 * straight lines next to people). It shows the newest finished game picture; until the next one is ready it moves the last one on with
 * its movement map. Its drawing uses a second Vulkan queue, so it does not wait behind the game's heavy frame.
 * Included by vr_xr_android.c. */
#define NGF 4
typedef struct {
    VkImage col[2], mv[2]; VkImageView cv[2], mvv[2]; VkDescriptorSet ds[2]; uint32_t w, h; VkFormat f; VkFence fence;
    float head[3][4]; XrTime t; double dt; int eyes, maps, calm; float ffn, nz, fz, part, turn;
    XrCompositionLayerQuad q[MAXQ + 2]; unsigned nq; int qi, bi;
} GameFrame;
static GameFrame gfr[NGF];
static int gf_w, gf_pend = -1, gf_front = -1, st_started;   /* being drawn by the game, finished and waiting, on show */
static pthread_mutex_t st_mx = PTHREAD_MUTEX_INITIALIZER; static pthread_cond_t st_cv = PTHREAD_COND_INITIALIZER;
static unsigned long st_ticks, st_seen; static XrTime st_disp, st_period = 27777778;
static VkDescriptorSetLayout st_dl; static VkDescriptorPool st_pool; static VkSampler st_near; static VkPipelineLayout st_pl;
static VkPipeline st_pc, st_pm, st_ps; static VkImage st_si[2]; static VkImageView st_sv[2]; static VkRenderPass st_rm;

static void st_wait(long ms) {
    struct timespec ts; clock_gettime(CLOCK_REALTIME, &ts); ts.tv_nsec += ms * 1000000;
    ts.tv_sec += ts.tv_nsec / 1000000000; ts.tv_nsec %= 1000000000; pthread_cond_timedwait(&st_cv, &st_mx, &ts);
}
static VkImage st_image(uint32_t w, uint32_t h, VkFormat f, VkImageUsageFlags use, VkImageView *v) {
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO }; ci.imageType = VK_IMAGE_TYPE_2D; ci.format = f;
    ci.extent.width = w; ci.extent.height = h; ci.extent.depth = 1; ci.mipLevels = ci.arrayLayers = 1; ci.samples = VK_SAMPLE_COUNT_1_BIT; ci.usage = use;
    VkImage img; VkMemoryRequirements mr; VkPhysicalDeviceMemoryProperties mp; VkDeviceMemory mem; uint32_t type = 0;
    if (pvkCreateImage(vkd, &ci, 0, &img)) return 0;
    pvkGetImageMemoryRequirements(vkd, img, &mr); pvkGetPhysicalDeviceMemoryProperties(vkpd, &mp);
    for (uint32_t i = 0; i < mp.memoryTypeCount; i++) if ((mr.memoryTypeBits >> i & 1) && (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) { type = i; break; }
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, 0, mr.size, type };
    if (pvkAllocateMemory(vkd, &ai, 0, &mem) || pvkBindImageMemory(vkd, img, mem, 0)) return 0;
    return (*v = bl_view(img, f)) ? img : 0;
}
static VkPipeline st_pipe(VkRenderPass rp, const uint32_t *fsc, size_t fsz, int depth) {
    VKF(vkCreateShaderModule); VKF(vkCreateGraphicsPipelines);
    VkShaderModule vs, fs; VkShaderModuleCreateInfo mc = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    mc.codeSize = sizeof ws_vert; mc.pCode = ws_vert; if (vkCreateShaderModule(vkd, &mc, 0, &vs)) return 0;
    mc.codeSize = fsz; mc.pCode = fsc; if (vkCreateShaderModule(vkd, &mc, 0, &fs)) return 0;
    VkPipelineShaderStageCreateInfo st[2] = { { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO }, { VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO } };
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT; st[0].module = vs; st[0].pName = "main"; st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT; st[1].module = fs; st[1].pName = "main";
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO }; ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO }; vp.viewportCount = vp.scissorCount = 1;
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO }; rs.lineWidth = 1;
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO }; ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO }; ds.depthTestEnable = ds.depthWriteEnable = depth; ds.depthCompareOp = VK_COMPARE_OP_ALWAYS;
    VkPipelineColorBlendAttachmentState ba; memset(&ba, 0, sizeof ba); ba.colorWriteMask = 15;
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO }; cb.attachmentCount = 1; cb.pAttachments = &ba;
    VkDynamicState dy[2] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR };
    VkPipelineDynamicStateCreateInfo dsi = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO }; dsi.dynamicStateCount = 2; dsi.pDynamicStates = dy;
    VkGraphicsPipelineCreateInfo gp = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO }; gp.stageCount = 2; gp.pStages = st; gp.pVertexInputState = &vi; gp.pInputAssemblyState = &ia;
    gp.pViewportState = &vp; gp.pRasterizationState = &rs; gp.pMultisampleState = &ms; gp.pDepthStencilState = &ds; gp.pColorBlendState = &cb; gp.pDynamicState = &dsi; gp.layout = st_pl; gp.renderPass = rp;
    VkPipeline p = 0; return vkCreateGraphicsPipelines(vkd, 0, 1, &gp, 0, &p) ? 0 : p;
}
static int st_init(void) {                               /* under xmx, once */
    static int made; if (made) return made == 1;
    made = 2; if (!bl_state) bl_init();
    if (bl_state != 1) return 0;
    VKF(vkCreateDescriptorSetLayout); VKF(vkCreatePipelineLayout); VKF(vkCreateDescriptorPool); VKF(vkCreateSampler); VKF(vkCreateRenderPass);
    VkDescriptorSetLayoutBinding lb[4]; memset(lb, 0, sizeof lb);
    for (int i = 0; i < 4; i++) { lb[i].binding = (uint32_t)i; lb[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; lb[i].descriptorCount = 1; lb[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT; }
    VkDescriptorSetLayoutCreateInfo lc = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO }; lc.bindingCount = 4; lc.pBindings = lb;
    if (vkCreateDescriptorSetLayout(vkd, &lc, 0, &st_dl)) return 0;
    VkPushConstantRange pr = { VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16 };
    VkPipelineLayoutCreateInfo plc = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO }; plc.setLayoutCount = 1; plc.pSetLayouts = &st_dl; plc.pushConstantRangeCount = 1; plc.pPushConstantRanges = &pr;
    if (vkCreatePipelineLayout(vkd, &plc, 0, &st_pl)) return 0;
    VkDescriptorPoolSize ps = { VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 8 * NGF };
    VkDescriptorPoolCreateInfo dc = { VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO }; dc.maxSets = 2 * NGF; dc.poolSizeCount = 1; dc.pPoolSizes = &ps;
    if (vkCreateDescriptorPool(vkd, &dc, 0, &st_pool)) return 0;
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO }; si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(vkd, &si, 0, &st_near)) return 0;
    VkAttachmentDescription ad[2]; memset(ad, 0, sizeof ad); ad[0].format = VK_FORMAT_R16G16B16A16_SFLOAT; ad[1].format = (VkFormat)ws_df;
    for (int i = 0; i < 2; i++) {
        ad[i].samples = VK_SAMPLE_COUNT_1_BIT; ad[i].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ad[i].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ad[i].stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE; ad[i].stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        ad[i].finalLayout = i ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL : VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    }
    VkAttachmentReference ar = { 0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL }, dr = { 1, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL };
    VkSubpassDescription sd = { 0, VK_PIPELINE_BIND_POINT_GRAPHICS }; sd.colorAttachmentCount = 1; sd.pColorAttachments = &ar; sd.pDepthStencilAttachment = &dr;
    VkRenderPassCreateInfo rc = { VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO }; rc.attachmentCount = 2; rc.pAttachments = ad; rc.subpassCount = 1; rc.pSubpasses = &sd;
    if (vkCreateRenderPass(vkd, &rc, 0, &st_rm)) return 0;
    if (!(st_pc = st_pipe(bl_rp, st_col, sizeof st_col, 0)) || !(st_pm = st_pipe(st_rm, st_mov, sizeof st_mov, 1))) return 0;
    for (int i = 0; i < NGF; i++) { VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO }; if (pvkCreateFence(vkd, &fi, 0, &gfr[i].fence)) return 0; }
    for (int e = 0; e < 2; e++) if (!(st_si[e] = st_image(ws_w, ws_h, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &st_sv[e]))) return 0;
    made = 1; return 1;
}
static int st_frame_images(GameFrame *g, uint32_t w, uint32_t h, VkFormat f) {
    if (g->w) return g->w == w && g->h == h && g->f == f;
    VKF(vkAllocateDescriptorSets); VKF(vkUpdateDescriptorSets);
    for (int e = 0; e < 2; e++) {
        if (!(g->col[e] = st_image(w, h, f, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, &g->cv[e]))) return 0;
        if (!(g->mv[e] = st_image(ws_w, ws_h, VK_FORMAT_R16G16B16A16_SFLOAT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, &g->mvv[e]))) return 0;
        VkDescriptorSetAllocateInfo da = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, 0, st_pool, 1, &st_dl };
        if (vkAllocateDescriptorSets(vkd, &da, &g->ds[e])) return 0;
        VkDescriptorImageInfo ii[4] = { { bl_lin, g->cv[e], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL }, { bl_lin, g->mvv[e], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL }, { st_near, g->mvv[e], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL }, { bl_lin, st_sv[e], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL } };
        VkWriteDescriptorSet wr[4]; memset(wr, 0, sizeof wr);
        for (int i = 0; i < 4; i++) { wr[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET; wr[i].dstSet = g->ds[e]; wr[i].dstBinding = (uint32_t)i; wr[i].descriptorCount = 1; wr[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER; wr[i].pImageInfo = &ii[i]; }
        vkUpdateDescriptorSets(vkd, 4, wr, 0, 0);
    }
    g->w = w; g->h = h; g->f = f; return 1;
}
static VkImage st_map(int e) { return gfr[gf_w].mv[e]; }   /* where this frame's movement map goes */
/* game thread, under xmx: keep this eye's picture */
static int st_eye(int e, const VrbVkTex *t, const float b[4]) {
    GameFrame *g = &gfr[gf_w]; uint32_t f = t->format;
    float u0 = fminf(b[0], b[2]), u1 = fmaxf(b[0], b[2]), v0 = fminf(b[1], b[3]), v1 = fmaxf(b[1], b[3]);
    VkFormat mf = is_bgra(f) ? VK_FORMAT_B8G8R8A8_SRGB : (f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_R8G8B8A8_SRGB) ? VK_FORMAT_R8G8B8A8_SRGB : VK_FORMAT_UNDEFINED;
    int32_t x0 = (int32_t)(u0 * t->width + 0.5f), y0 = (int32_t)(v0 * t->height + 0.5f);
    uint32_t w = (uint32_t)((u1 - u0) * t->width + 0.5f), h = (uint32_t)((v1 - v0) * t->height + 0.5f);
    if (!mf || !w || !h || !st_init() || !st_frame_images(g, w, h, mf)) return 0;
    VkCommandBuffer cb = cb_begin();
    barrier(cb, g->col[e], VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 0, VK_ACCESS_TRANSFER_WRITE_BIT);
    VkImageCopy r = { { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { x0, y0, 0 }, { VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1 }, { 0, 0, 0 }, { w, h, 1 } };
    pvkCmdCopyImage(cb, (VkImage)t->image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, g->col[e], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    barrier(cb, g->col[e], VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
    cb_submit(cb); return 1;
}
/* game thread, not under xmx: wait until the loop has taken the picture before */
static void st_room(void) {
    pthread_mutex_lock(&st_mx); for (int i = 0; i < 20 && gf_pend >= 0; i++) st_wait(20); pthread_mutex_unlock(&st_mx);
}
static void st_quads_release(GameFrame *g) {
    for (int i = 0; i < g->qi; i++) slot_release(&qslots[i]);
    for (int i = 0; i < g->bi; i++) slot_release(&beams[i]);
    g->qi = g->bi = 0;
}
/* game thread, under xmx: the frame is complete */
static void st_publish(const VrbQuad **order, unsigned no) {
    static XrTime last; GameFrame *g = &gfr[gf_w];
    pthread_mutex_lock(&st_mx);
    if (gf_pend >= 0) { st_quads_release(&gfr[gf_pend]); gf_pend = -1; }   /* never taken (headset asleep): dropped */
    pthread_mutex_unlock(&st_mx);
    if (!st_init()) return;
    g->eyes = eye_in[0] && eye_in[1]; memcpy(g->head, frame_head, sizeof g->head);
    g->t = frame_time; g->dt = last ? (double)(frame_time - last) * 1e-9 : 0.0417; last = frame_time;
    g->maps = g->eyes && ws_fill(); g->calm = ws_calm; g->part = ws_part; g->turn = ws_turn; g->nz = ws_old[0].n; g->fz = ws_old[0].f; g->ffn = g->fz > g->nz ? g->fz / (g->fz - g->nz) : 1;
    g->nq = 0; g->qi = g->bi = 0;
    for (unsigned i = 0; i < no; i++) {
        const VrbQuad *q = order[i]; Slot *S;
        if (!q->tex.image) { if (g->bi >= 2) continue; S = &beams[g->bi]; if (!slot_solid(S)) continue; g->bi++; }
        else { if (g->qi >= MAXQ) continue; S = &qslots[g->qi]; if (!slot_copy(S, &q->tex, q->bounds)) continue; g->qi++; }
        XrCompositionLayerQuad *L = &g->q[g->nq++]; memset(L, 0, sizeof *L);
        L->type = XR_TYPE_COMPOSITION_LAYER_QUAD; L->layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
        L->space = xspace; L->eyeVisibility = XR_EYE_VISIBILITY_BOTH; L->subImage.swapchain = S->sc;
        L->subImage.imageRect.extent.width = (int32_t)S->w; L->subImage.imageRect.extent.height = (int32_t)S->h;
        L->pose = m_to_pose(q->m); L->size.width = q->width_m; L->size.height = q->height_m;
    }
    pvkResetFences(vkd, 1, &g->fence);
    pthread_mutex_lock(&g_vk_queue_lock); pvkQueueSubmit(vkq0, 0, 0, g->fence); pthread_mutex_unlock(&g_vk_queue_lock);
    pthread_mutex_lock(&st_mx); gf_pend = gf_w; gf_w = (gf_w + 1) % NGF; pthread_mutex_unlock(&st_mx);
}
static VkFramebuffer st_fb(VkRenderPass rp, VkImage a, VkImage b, VkFormat fa, uint32_t w, uint32_t h) {
    static struct { VkImage a, b; VkFramebuffer fb; } c[32]; static int n;
    for (int i = 0; i < n; i++) if (c[i].a == a && c[i].b == b) return c[i].fb;
    if (n == 32) return 0;
    VKF(vkCreateFramebuffer); VKF(vkCreateImageView); VkImageView v[2] = { bl_view(a, fa), 0 };
    if (!v[0]) return 0;
    if (b) {
        VkImageViewCreateInfo vc = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO }; vc.image = b; vc.viewType = VK_IMAGE_VIEW_TYPE_2D; vc.format = (VkFormat)ws_df;
        vc.subresourceRange.aspectMask = VK_IMAGE_ASPECT_DEPTH_BIT | (ws_df == VK_FORMAT_D24_UNORM_S8_UINT ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
        vc.subresourceRange.levelCount = vc.subresourceRange.layerCount = 1; if (vkCreateImageView(vkd, &vc, 0, &v[1])) return 0;
    }
    VkFramebufferCreateInfo fc = { VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO }; fc.renderPass = rp; fc.attachmentCount = b ? 2 : 1; fc.pAttachments = v; fc.width = w; fc.height = h; fc.layers = 1;
    if (vkCreateFramebuffer(vkd, &fc, 0, &c[n].fb)) return 0;
    c[n].a = a; c[n].b = b; return c[n++].fb;
}
static void *steady_loop(void *arg) {
    (void)arg; wt_off = 1; setpriority(PRIO_PROCESS, 0, -8);
    VkCommandPool pool; VkCommandBuffer cbv[2]; VkFence fv[2];
    VkCommandPoolCreateInfo pci = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, 0, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, vkqf }; pvkCreateCommandPool(vkd, &pci, 0, &pool);
    VkCommandBufferAllocateInfo cai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, 0, pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2 }; pvkAllocateCommandBuffers(vkd, &cai, cbv);
    for (int i = 0; i < 2; i++) { VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, 0, VK_FENCE_CREATE_SIGNALED_BIT }; pvkCreateFence(vkd, &fi, 0, &fv[i]); }
    PFN_vkCmdBeginRenderPass bp = CQ(vkCmdBeginRenderPass); PFN_vkCmdEndRenderPass ep = CQ(vkCmdEndRenderPass); PFN_vkCmdBindPipeline bi = CQ(vkCmdBindPipeline);
    PFN_vkCmdBindDescriptorSets bs = CQ(vkCmdBindDescriptorSets); PFN_vkCmdPushConstants pc = CQ(vkCmdPushConstants); PFN_vkCmdSetViewport sv = CQ(vkCmdSetViewport);
    PFN_vkCmdSetScissor ss = CQ(vkCmdSetScissor); PFN_vkCmdDraw dr = CQ(vkCmdDraw); PFN_vkGetFenceStatus gs = CQ(vkGetFenceStatus);
    /* GPU time of the two steps: finding the source, drawing the eyes */
    VKF(vkCreateQueryPool); VKF(vkGetQueryPoolResults); VKF(vkGetPhysicalDeviceProperties); PFN_vkCmdResetQueryPool rq = CQ(vkCmdResetQueryPool); PFN_vkCmdWriteTimestamp wq = CQ(vkCmdWriteTimestamp);
    VkQueryPool qp = 0; VkQueryPoolCreateInfo qc = { VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO }; qc.queryType = VK_QUERY_TYPE_TIMESTAMP; qc.queryCount = 6;
    VkPhysicalDeviceProperties prp; float tsp = 52.08f; if (vkGetPhysicalDeviceProperties) { vkGetPhysicalDeviceProperties(vkpd, &prp); tsp = prp.limits.timestampPeriod; }
    if (!vkCreateQueryPool || !vkGetQueryPoolResults || !rq || !wq || vkCreateQueryPool(vkd, &qc, 0, &qp)) qp = 0;
    double g1 = 0, g2 = 0, tend = 0; unsigned ng = 0;
    float prev_head[3][4], lag = 0; int have_prev = 0; XrTime lastT = 0;
    unsigned n = 0, fresh = 0, moved = 0, nomap = 0, hold = 0, ndrew = 0; double lat = 0, latmax = 0, log0 = vrb_seconds();
    const char *sy = getenv("L4D2_STEADY_SYNTH"); int synth = sy && atoi(sy) > 0;
    const char *tu = getenv("L4D2_STEADY_TURN"); float turn_max = tu ? (float)atof(tu) : 10;   /* a stick turn is moved on by this many degrees at most */
    host_log("xr: steady loop started (second queue %s)", vkq != vkq0 ? "yes" : "no");
    for (unsigned tick = 0;; tick++) {
        pthread_mutex_lock(&xmx); poll_events(); int run = xrunning; pthread_mutex_unlock(&xmx);
        if (!run) { usleep(20000); lastT = 0; continue; }
        XrFrameState fs = { XR_TYPE_FRAME_STATE }; if (XR_FAILED(pxrWaitFrame(xs, 0, &fs))) { usleep(5000); continue; }
        XrFrameBeginInfo fb = { XR_TYPE_FRAME_BEGIN_INFO }; XRQ(pxrBeginFrame(xs, &fb));
        XrTime T = fs.predictedDisplayTime; double step = lastT ? (double)(T - lastT) * 1e-9 : 0.0278; lastT = T; int isnew = 0, old = -1, drew = 0;
        pthread_mutex_lock(&st_mx);
        if (gf_pend >= 0 && gs(vkd, gfr[gf_pend].fence) == VK_SUCCESS) { old = gf_front; gf_front = gf_pend; gf_pend = -1; isnew = 1; st_quads_release(&gfr[gf_front]); }
        st_disp = T; st_period = fs.predictedDisplayPeriod > 0 ? fs.predictedDisplayPeriod : 27777778; st_ticks++; pthread_cond_broadcast(&st_cv); int fr = gf_front;
        pthread_mutex_unlock(&st_mx);
        if (isnew && old >= 0) { memcpy(prev_head, gfr[old].head, sizeof prev_head); have_prev = gfr[old].eyes; }
        static XrCompositionLayerProjectionView pv[2]; static int shown = -1, shown_flat; XrCompositionLayerProjection proj = { XR_TYPE_COMPOSITION_LAYER_PROJECTION };
        const XrCompositionLayerBaseHeader *layers[MAXQ + 3]; uint32_t nl = 0;
        static XrFrameSynthesisInfoEXT fi[2]; static XrCompositionLayerSettingsFB ls = { XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB };
        if (fr >= 0 && gfr[fr].eyes && fs.shouldRender) {
            GameFrame *g = &gfr[fr]; float age = (float)((double)(T - g->t) * 1e-9), k = 0; n++; fresh += isnew;
            if (isnew) lag = lag == 0 || age < lag ? age : lag + (age - lag) * 0.02f;   /* the usual delay of a new picture */
            double dt = g->dt > 0.012 && g->dt < 0.2 ? g->dt : 0.0417; int maps = g->maps && have_prev;
            if (maps && !g->calm) { k = (age - lag) / (float)dt; if (k < 0.06f) k = 0; if (k > 1.3f) k = 1.3f; if (k * g->turn > turn_max) k = turn_max / g->turn; } else nomap += !maps;
            moved += k > 0; hold += !isnew && k == 0;
            int again = k == 0 && !isnew && shown == fr && shown_flat && !synth;   /* the picture sent last time is still right */
            if (again) { proj.space = xspace; proj.viewCount = 2; proj.views = pv; if (ls_flags) { ls.layerFlags = ls_flags; proj.next = &ls; } layers[nl++] = (const XrCompositionLayerBaseHeader *)&proj; rec_ask(&proj, T); }
            VkImage ci[2], mi[2], di[2]; VkFramebuffer cf[2], mf[2]; int ok = !again;
            for (int e = 0; e < 2 && ok; e++) ok = slot_size(&eyes[e], g->w, g->h) && (ci[e] = slot_acquire(&eyes[e])) && (cf[e] = st_fb(bl_rp, ci[e], 0, (VkFormat)sc_rgba, g->w, g->h));
            for (int e = 0; e < 2 && ok && maps && synth; e++)
                ok = ws_slot(&ws_mv[e], VK_FORMAT_R16G16B16A16_SFLOAT, XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT) && ws_slot(&ws_dp[e], ws_df, XR_SWAPCHAIN_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT)
                     && (mi[e] = slot_acquire(&ws_mv[e])) && (di[e] = slot_acquire(&ws_dp[e])) && (mf[e] = st_fb(st_rm, mi[e], di[e], VK_FORMAT_R16G16B16A16_SFLOAT, ws_w, ws_h));
            if (ok) {
                VkCommandBuffer cb = cbv[tick & 1]; pvkWaitForFences(vkd, 1, &fv[tick & 1], VK_TRUE, UINT64_MAX); pvkResetFences(vkd, 1, &fv[tick & 1]);
                VkCommandBufferBeginInfo bg = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, 0, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT }; pvkBeginCommandBuffer(cb, &bg);
                uint32_t q0 = (tick & 1) * 3; if (qp) { rq(cb, qp, q0, 3); wq(cb, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, qp, q0); }
                float p[4] = { k / g->part, (float)(step / dt) / g->part, g->ffn, 0 };
                if (k > 0 && (st_ps || (st_ps = st_pipe(ws_rp, st_sol, sizeof st_sol, 0)))) for (int e = 0; e < 2; e++) {
                    VkFramebuffer sf = st_fb(ws_rp, st_si[e], 0, VK_FORMAT_R16G16B16A16_SFLOAT, ws_w, ws_h); if (!sf) break;
                    ws_barrier(cb, st_si[e], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
                    VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO }; rb.renderPass = ws_rp; rb.framebuffer = sf; rb.renderArea.extent.width = ws_w; rb.renderArea.extent.height = ws_h;
                    bp(cb, &rb, VK_SUBPASS_CONTENTS_INLINE); bi(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, st_ps); bs(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, st_pl, 0, 1, &g->ds[e], 0, 0);
                    VkViewport vp = { 0, 0, (float)ws_w, (float)ws_h, 0, 1 }; VkRect2D sc = { { 0, 0 }, { ws_w, ws_h } }; sv(cb, 0, 1, &vp); ss(cb, 0, 1, &sc);
                    pc(cb, st_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, p); dr(cb, 3, 1, 0, 0); ep(cb);
                    ws_barrier(cb, st_si[e], VK_IMAGE_ASPECT_COLOR_BIT, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
                }
                if (qp) wq(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, q0 + 1);
                for (int pass = 0; pass < (maps && synth ? 2 : 1); pass++) for (int e = 0; e < 2; e++) {
                    uint32_t w = pass ? ws_w : g->w, h = pass ? ws_h : g->h;
                    VkRenderPassBeginInfo rb = { VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO }; rb.renderPass = pass ? st_rm : bl_rp; rb.framebuffer = pass ? mf[e] : cf[e]; rb.renderArea.extent.width = w; rb.renderArea.extent.height = h;
                    bp(cb, &rb, VK_SUBPASS_CONTENTS_INLINE); bi(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, pass ? st_pm : st_pc); bs(cb, VK_PIPELINE_BIND_POINT_GRAPHICS, st_pl, 0, 1, &g->ds[e], 0, 0);
                    VkViewport vp = { 0, 0, (float)w, (float)h, 0, 1 }; VkRect2D sc = { { 0, 0 }, { w, h } }; sv(cb, 0, 1, &vp); ss(cb, 0, 1, &sc);
                    pc(cb, st_pl, VK_SHADER_STAGE_FRAGMENT_BIT, 0, 16, p); dr(cb, 3, 1, 0, 0); ep(cb);
                }
                if (qp) wq(cb, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, qp, q0 + 2);
                pvkEndCommandBuffer(cb); VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO }; si.commandBufferCount = 1; si.pCommandBuffers = &cb;
                pthread_mutex_lock(xq); pvkQueueSubmit(vkq, 1, &si, fv[tick & 1]); pthread_mutex_unlock(xq); drew = 1; shown = fr; shown_flat = k == 0;
                float head[3][4]; memcpy(head, g->head, sizeof head);
                if (k > 0) { float ip[3][4], d[3][4], dk[3][4]; ws_inv(ip, prev_head); m_mul(d, ip, g->head); m_pow(dk, d, k); m_mul(dk, g->head, dk); for (int i = 0; i < 3; i++) head[i][3] = dk[i][3]; }   /* leaning; the turning is the headset's */
                for (int e = 0; e < 2; e++) {
                    float eh[3][4], m[3][4]; vrb_eye_to_head(e, eh); m_mul(m, head, eh); memset(&pv[e], 0, sizeof pv[e]); pv[e].type = XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW; pv[e].pose = m_to_pose(m);
                    const float *t = tan_frozen ? tan_used[e] : tan_[e];
                    pv[e].fov.angleLeft = -atanf(t[0]); pv[e].fov.angleRight = atanf(t[1]); pv[e].fov.angleUp = atanf(t[2]); pv[e].fov.angleDown = -atanf(t[3]);
                    pv[e].subImage.swapchain = eyes[e].sc; pv[e].subImage.imageRect.extent.width = (int32_t)g->w; pv[e].subImage.imageRect.extent.height = (int32_t)g->h;
                    if (maps && synth) {
                        XrSwapchainSubImage mm = { ws_mv[e].sc, { { 0, 0 }, { (int32_t)ws_w, (int32_t)ws_h } }, 0 }, dd = mm; dd.swapchain = ws_dp[e].sc;
                        memset(&fi[e], 0, sizeof fi[e]); fi[e].type = XR_TYPE_FRAME_SYNTHESIS_INFO_EXT; fi[e].motionVectorSubImage = mm; fi[e].depthSubImage = dd;
                        fi[e].motionVectorScale.x = fi[e].motionVectorScale.y = fi[e].motionVectorScale.z = 1; fi[e].appSpaceDeltaPose.orientation.w = 1; fi[e].maxDepth = 1;
                        fi[e].nearZ = g->nz / WS_UNITS; fi[e].farZ = g->fz / WS_UNITS; pv[e].next = &fi[e];
                    }
                }
                proj.space = xspace; proj.viewCount = 2; proj.views = pv;
                if (ls_flags) { ls.layerFlags = ls_flags; proj.next = &ls; }
                layers[nl++] = (const XrCompositionLayerBaseHeader *)&proj; rec_ask(&proj, T);   /* this question also unlocks the top graphics clock */
            }
            for (int e = 0; e < 2; e++) { slot_release(&eyes[e]); slot_release(&ws_mv[e]); slot_release(&ws_dp[e]); }
        }
        if (fr >= 0) for (unsigned i = 0; i < gfr[fr].nq; i++) layers[nl++] = (const XrCompositionLayerBaseHeader *)&gfr[fr].q[i];
        XrFrameEndInfo fe = { XR_TYPE_FRAME_END_INFO }; fe.displayTime = T; fe.environmentBlendMode = XR_ENVIRONMENT_BLEND_MODE_OPAQUE; fe.layerCount = nl; fe.layers = layers;
        double s0 = vrb_seconds(); XrResult r = XRQ(pxrEndFrame(xs, &fe)); tend += vrb_seconds() - s0;
        { static int said; if (XR_FAILED(r) && said++ < 8) host_log("xr: xrEndFrame failed (%d) in the steady loop, %u layers", (int)r, nl); }
        if (drew) { pvkWaitForFences(vkd, 1, &fv[tick & 1], VK_TRUE, 50000000); double q = vrb_seconds() - s0; lat += q; ndrew++;
            uint64_t ts[3]; if (qp && !vkGetQueryPoolResults(vkd, qp, (tick & 1) * 3, 3, sizeof ts, ts, 8, VK_QUERY_RESULT_64_BIT)) { g1 += (double)(ts[1] - ts[0]) * tsp * 1e-6; g2 += (double)(ts[2] - ts[1]) * tsp * 1e-6; ng++; } if (q > latmax) latmax = q; }
        double now = vrb_seconds(), el = now - log0;
        if (el > 5) {
            if (n) host_log("xr: steady loop: %.1f pictures/s, %.1f new from the game, %.1f moved on, %.1f shown again, %.1f without maps; own drawing done after %.1f ms (longest %.1f), step %.1f ms; GPU search %.2f draw %.2f ms, end call %.2f ms",
                            n / el, fresh / el, moved / el, hold / el, nomap / el, lat / (ndrew ? ndrew : 1) * 1000, latmax * 1000, step * 1000, g1 / (ng ? ng : 1), g2 / (ng ? ng : 1), tend / n * 1000); g1 = g2 = tend = 0; ng = 0;
            n = fresh = moved = nomap = hold = ndrew = 0; lat = latmax = 0; log0 = now;
        }
    }
    return 0;
}
/* game thread: the poses for its next frame, at most one frame per headset frame */
static void st_wait_frame(void) {
    if (!st_started) { st_started = 1; pthread_t t; pthread_create(&t, 0, steady_loop, 0); pthread_detach(t); }
    pthread_mutex_lock(&st_mx);
    for (int i = 0; i < 3 && st_ticks == st_seen; i++) st_wait(30);
    st_seen = st_ticks; XrTime T = st_disp + st_period;
    pthread_mutex_unlock(&st_mx);
    pthread_mutex_lock(&xmx);
    if (st_disp && xrunning) {
        frame_time = T > frame_time ? T : frame_time + 1; frame_begun = 1; views_update(frame_time); locate(xview, frame_time, &cur[0]);
        if (!cur[0].valid || test_head()) still_pose(&cur[0], 0, 1.7f, 0);
        read_input(frame_time); memcpy(frame_head, cur[0].m, sizeof frame_head); wt_ret = vrb_seconds();
    } else {
        still_pose(&cur[0], 0, 1.7f, 0); still_pose(&cur[1], -0.2f, 1.2f, -0.3f); still_pose(&cur[2], 0.2f, 1.2f, -0.3f); cur_aim[0] = cur[1]; cur_aim[1] = cur[2];
    }
    pthread_mutex_unlock(&xmx);
}
