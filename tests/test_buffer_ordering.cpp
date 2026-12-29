/* Real Vulkan regression: a queued draw retains vertices after a CPU update. */
#include "svga3_device.h"
#include <cstdio>
#include <cstring>
#include <vector>
#include <algorithm>
#include <limits>

#ifdef SVGA3_TEST_SUBMIT_DRAWS
// Run the same pixel/order contracts with each draw in a separate submission.
static Svga3VlknStatus drawAndSubmit(Svga3VlknDevice *dev, uint32_t cid,
    SVGA3dPrimitiveType type, const SVGA3dVertexDecl *decls, uint32_t numDecls,
    const SVGA3dPrimitiveRange *ranges, uint32_t numRanges) {
  auto status = svga3_vlkn_context_draw(dev, cid, type, decls, numDecls, ranges, numRanges);
  return status == SVGA3_VLKN_SUCCESS ? svga3_vlkn_device_submit(dev) : status;
}
#define svga3_vlkn_context_draw drawAndSubmit
#endif
#define DST(t, n) (0x800f0000u | (((t) & 7) << 28) | (((t) & 24) << 8) | (n))
#define SRC(t, n) (0x80e40000u | (((t) & 7) << 28) | (((t) & 24) << 8) | (n))
static uint32_t floatBits(float value) { uint32_t bits; memcpy(&bits,&value,4); return bits; }
static bool batched_image_transfer_regression() {
  Svga3VlknConfig cfg{};cfg.enableValidationLayers=true;
  auto *d=svga3_vlkn_device_create(&cfg);if(!d)return false;
  d->surfaceMgr->enableImageTransferBatching(true);
  d->backend->enablePerformanceCounters(true);d->backend->resetPerformanceCounters();
  bool ok=true;SVGA3dSize small{4,4,1},large{8,8,1};
  for(unsigned sid=101;sid<=103;++sid)
    ok &= svga3_vlkn_surface_define(d,sid,SVGA3D_SURFACE_HINT_TEXTURE,SVGA3D_A8R8G8B8,sid==103?&large:&small,1)==SVGA3_VLKN_SUCCESS;
  uint32_t original[16],changed[16];
  for(unsigned i=0;i<16;++i) { original[i]=0xff000000u+i*0x000d0703u;changed[i]=0xff800000u+i*0x00030507u; }
  ok &= svga3_vlkn_surface_dma_upload(d,101,0,nullptr,original,16)==SVGA3_VLKN_SUCCESS;
  const auto complete=d->backend->completedSubmissionSerial();
  SVGA3dCopyBox copy{0,0,0,4,4,1,0,0,0};
  ok &= svga3_vlkn_surface_copy(d,101,102,&copy,1)==SVGA3_VLKN_SUCCESS;
  SVGA3dBox source{0,0,0,4,4,1},destination{0,0,0,8,8,1};
  ok &= svga3_vlkn_surface_stretch_blt(d,102,103,&source,&destination,SVGA3D_STRETCH_BLT_POINT)==SVGA3_VLKN_SUCCESS;
  ok &= d->backend->completedSubmissionSerial()==complete;
  // A later source upload cannot change the already queued copy and blit.
  ok &= svga3_vlkn_surface_dma_upload(d,101,0,nullptr,changed,16)==SVGA3_VLKN_SUCCESS;
  uint32_t scaled[64]{};
  ok &= svga3_vlkn_surface_dma_download(d,103,0,nullptr,scaled,32)==SVGA3_VLKN_SUCCESS;
  for(unsigned y=0;y<8;++y)for(unsigned x=0;x<8;++x)ok &= scaled[y*8+x]==original[(y/2)*4+x/2];
  ok &= d->backend->performanceCounters()->queueSubmissions==1;
  uint32_t current[16]{};
  ok &= svga3_vlkn_surface_dma_download(d,101,0,nullptr,current,16)==SVGA3_VLKN_SUCCESS && !memcmp(current,changed,sizeof(current));
  // Buffer copies keep their synchronous CPU-readback contract.
  SVGA3dSize bytes{64,1,1};
  for(unsigned sid=104;sid<=105;++sid)
    ok &= svga3_vlkn_surface_define(d,sid,SVGA3D_SURFACE_HINT_VERTEXBUFFER,SVGA3D_BUFFER,&bytes,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_upload(d,104,0,nullptr,original,64)==SVGA3_VLKN_SUCCESS;
  copy={0,0,0,64,1,1,0,0,0};
  ok &= svga3_vlkn_surface_copy(d,104,105,&copy,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_download(d,105,0,nullptr,current,64)==SVGA3_VLKN_SUCCESS && !memcmp(current,original,sizeof(current));
  d->contextMgr->clear();d->surfaceMgr->clear();d->backend->shutdown();
  ok &= !d->backend->validationErrors() && !d->backend->validationWarnings();
  svga3_vlkn_device_destroy(d);
  printf("batched image copy/blit ordering, later source update and synchronous buffer copy: %s\n",ok?"PASS":"FAIL");
  return ok;
}
static bool constant_epoch_regression() {
  Svga3VlknConfig cfg{}; cfg.enableValidationLayers=true;
  auto *d=svga3_vlkn_device_create(&cfg); if (!d) return false;
  bool ok=svga3_vlkn_context_create(d,1)==SVGA3_VLKN_SUCCESS;
  SVGA3dSize target{4,4,1}, vertices{36,1,1};
  ok &= svga3_vlkn_surface_define(d,1,0,SVGA3D_A8R8G8B8,&target,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_define(d,2,SVGA3D_SURFACE_HINT_VERTEXBUFFER,SVGA3D_BUFFER,&vertices,1)==SVGA3_VLKN_SUCCESS;
  const float positions[]{-1,-1,0,3,-1,0,-1,3,0};
  ok &= svga3_vlkn_surface_dma_upload(d,2,0,nullptr,positions,36)==SVGA3_VLKN_SUCCESS;
  const uint32_t vs[]{0xfffe0300,31u|(2u<<24),0x80000000,DST(1,0),
    31u|(2u<<24),0x80000000,DST(6,0),1u|(2u<<24),DST(6,0),SRC(1,0),0xffff};
  const uint32_t ps[]{0xffff0300,1u|(2u<<24),DST(8,0),SRC(2,0),0xffff};
  ok &= svga3_vlkn_context_define_shader(d,1,1,SVGA3D_SHADERTYPE_VS,vs,sizeof(vs)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_define_shader(d,1,1,SVGA3D_SHADERTYPE_PS,ps,sizeof(ps)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_VS,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_PS,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_target(d,1,SVGA3D_RT_COLOR0,1,0,0)==SVGA3_VLKN_SUCCESS;
  SVGA3dRect viewport{0,0,4,4},left{0,0,2,4},right{2,0,2,4};
  ok &= svga3_vlkn_context_set_viewport(d,1,&viewport)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_CULLMODE,SVGA3D_FACE_NONE)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_SCISSORTESTENABLE,1)==SVGA3_VLKN_SUCCESS;
  SVGA3dVertexDecl decl{}; decl.identity.type=SVGA3D_DECLTYPE_FLOAT3; decl.identity.usage=SVGA3D_DECLUSAGE_POSITION; decl.array={2,0,12};
  SVGA3dPrimitiveRange range{}; range.primType=SVGA3D_PRIMITIVE_TRIANGLELIST; range.primitiveCount=1; range.indexArray.surfaceId=SVGA3D_INVALID_ID;
  auto draw=[&]() { return svga3_vlkn_context_draw(d,1,range.primType,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS; };
  const float colors[][4]{{1,0,0,1},{0,0,1,1},{0,1,0,1},{1,1,1,1}};
  const uint32_t expected[]{0xffff0000u,0xff0000ffu,0xff00ff00u,0xffffffffu};
  for (unsigned epoch=0;epoch<4;++epoch) {
    unsigned a=epoch%4,b=(epoch+1)%4;
    ok &= svga3_vlkn_surface_dma_upload(d,2,0,nullptr,positions,36)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_scissor_rect(d,1,&left)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<const uint32_t*>(colors[a]))==SVGA3_VLKN_SUCCESS;
    ok &= draw();
    ok &= svga3_vlkn_device_wait_idle(d)==SVGA3_VLKN_SUCCESS;
    // Reuse unchanged state after completion, then queue another unchanged
    // draw and a changed-color draw before observing either region.
    ok &= draw();
    ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<const uint32_t*>(colors[a]))==SVGA3_VLKN_SUCCESS;
    ok &= draw();
    ok &= svga3_vlkn_context_set_scissor_rect(d,1,&right)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<const uint32_t*>(colors[b]))==SVGA3_VLKN_SUCCESS;
    ok &= draw();
    uint32_t pixels[16]{};
    if (epoch == 1) {
      SVGA3dBox middleVertex{12,0,0,12,1,1};
      const float movedVertex[]{10,10,0};
      ok &= svga3_vlkn_surface_dma_upload(d,2,0,&middleVertex,movedVertex,12)==SVGA3_VLKN_SUCCESS;
      uint8_t mapped[36]{};
      ok &= svga3_vlkn_surface_dma_download(d,2,0,nullptr,mapped,36)==SVGA3_VLKN_SUCCESS;
      ok &= !memcmp(mapped,positions,12) && !memcmp(mapped+12,movedVertex,12) &&
          !memcmp(mapped+24,positions+6,12);
    }
    if (epoch == 2) {
      auto *vertexSurface = d->surfaceMgr->getSurface(2);
      const size_t oldSize = vertexSurface->bufferSize();
      const auto beforeGrowth = d->backend->completedSubmissionSerial();
      ok &= vertexSurface->ensureBufferSize(oldSize+17)==SVGA3_VLKN_SUCCESS;
      ok &= d->backend->completedSubmissionSerial()>beforeGrowth;
      auto *mapped = static_cast<const uint8_t *>(vertexSurface->bufferMapped());
      ok &= mapped && !memcmp(mapped,positions,sizeof(positions));
      if (mapped) for (size_t i=oldSize;i<vertexSurface->bufferSize();++i) ok &= mapped[i]==0;
    }
    // Later CPU writes must preserve the queued vertices across repeated
    // submission epochs.
    float hiddenPositions[9];
    for (unsigned i=0;i<9;++i) hiddenPositions[i]=positions[i]+(i%3==0 ? 10.0f : 0.0f);
    ok &= svga3_vlkn_surface_dma_upload(d,2,0,nullptr,hiddenPositions,36)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
    for (unsigned y=0;y<4;++y) for (unsigned x=0;x<4;++x)
      ok &= pixels[y*4+x]==expected[x<2?a:b];
  }
  // Dynamic raster state belongs to the shared command buffer. Alternate
  // contexts with different viewport/scissor values, then repeat after a
  // readback starts a new recording with otherwise unchanged guest state.
  ok &= svga3_vlkn_surface_dma_upload(d,2,0,nullptr,positions,36)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_create(d,2)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_define_shader(d,2,1,SVGA3D_SHADERTYPE_VS,vs,sizeof(vs)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_define_shader(d,2,1,SVGA3D_SHADERTYPE_PS,ps,sizeof(ps)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,2,SVGA3D_SHADERTYPE_VS,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,2,SVGA3D_SHADERTYPE_PS,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_target(d,2,SVGA3D_RT_COLOR0,1,0,0)==SVGA3_VLKN_SUCCESS;
  SVGA3dRect top{0,0,4,2};
  ok &= svga3_vlkn_context_set_viewport(d,2,&top)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_scissor_rect(d,2,&right)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_state(d,2,SVGA3D_RS_CULLMODE,SVGA3D_FACE_NONE)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_state(d,2,SVGA3D_RS_SCISSORTESTENABLE,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<const uint32_t*>(colors[0]))==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader_const(d,2,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<const uint32_t*>(colors[1]))==SVGA3_VLKN_SUCCESS;
  for (unsigned epoch=0;epoch<2;++epoch) {
    uint32_t pixels[16]{};
    ok &= svga3_vlkn_surface_dma_upload(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_scissor_rect(d,1,&left)==SVGA3_VLKN_SUCCESS;
    ok &= draw();
    ok &= svga3_vlkn_context_draw(d,2,range.primType,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS;
    ok &= draw();
    ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
    for (unsigned y=0;y<4;++y) for (unsigned x=0;x<4;++x)
      ok &= pixels[y*4+x] == (x<2 ? expected[0] : y<2 ? expected[1] : 0);
  }
  d->contextMgr->clear(); d->surfaceMgr->clear(); d->backend->shutdown();
  ok &= !d->backend->validationErrors() && !d->backend->validationWarnings();
  svga3_vlkn_device_destroy(d);
  printf("immutable constants across submission epochs: %s\n",ok?"PASS":"FAIL");
  return ok;
}
static bool gamma_and_relative_regression() {
  Svga3VlknConfig cfg{}; cfg.enableValidationLayers = true;
  auto *d=svga3_vlkn_device_create(&cfg); if (!d) return false;
  bool ok=svga3_vlkn_context_create(d,1)==SVGA3_VLKN_SUCCESS;
  SVGA3dSize target{4,4,1}, vertices{36,1,1}, texture{1,1,1};
  ok &= svga3_vlkn_surface_define(d,1,0,SVGA3D_A8R8G8B8,&target,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_define(d,2,SVGA3D_SURFACE_HINT_VERTEXBUFFER,SVGA3D_BUFFER,&vertices,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_define(d,3,SVGA3D_SURFACE_HINT_TEXTURE,SVGA3D_A8R8G8B8,&texture,1)==SVGA3_VLKN_SUCCESS;
  float positions[]{-1,-1,0,3,-1,0,-1,3,0}; uint32_t texel=0xff808080;
  ok &= svga3_vlkn_surface_dma_upload(d,2,0,nullptr,positions,36)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_upload(d,3,0,nullptr,&texel,4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_target(d,1,SVGA3D_RT_COLOR0,1,0,0)==SVGA3_VLKN_SUCCESS;
  SVGA3dRect vp{0,0,4,4};
  ok &= svga3_vlkn_context_set_viewport(d,1,&vp)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_CULLMODE,SVGA3D_FACE_NONE)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_texture(d,1,0,3)==SVGA3_VLKN_SUCCESS;
  SVGA3dVertexDecl decl{}; decl.identity.type=SVGA3D_DECLTYPE_FLOAT3; decl.identity.usage=SVGA3D_DECLUSAGE_POSITION; decl.array={2,0,12};
  SVGA3dPrimitiveRange range{}; range.primType=SVGA3D_PRIMITIVE_TRIANGLELIST; range.primitiveCount=1; range.indexArray.surfaceId=SVGA3D_INVALID_ID;
  const uint32_t samplePS[]{0xffff0300,31u|(2u<<24),0x80000005,DST(1,0),
    31u|(2u<<24),0x90000000,DST(10,0),66u|(3u<<24),DST(0,0),SRC(1,0),SRC(10,0),
    1u|(2u<<24),DST(8,0),SRC(0,0),0xffff};
  const uint32_t constantPS[]{0xffff0300,1u|(2u<<24),DST(8,0),SRC(2,0),0xffff};
  ok &= svga3_vlkn_context_define_shader(d,1,1,SVGA3D_SHADERTYPE_PS,samplePS,sizeof(samplePS)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_define_shader(d,1,2,SVGA3D_SHADERTYPE_PS,constantPS,sizeof(constantPS)/4)==SVGA3_VLKN_SUCCESS;
  uint32_t half[]{floatBits(.5f),floatBits(.5f),floatBits(.5f),floatBits(1)};
  ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,half)==SVGA3_VLKN_SUCCESS;
  uint32_t pixels[16]{};
  for (unsigned mode=0;mode<4;++mode) {
    bool sample=mode!=1, inputGamma=mode==0 || mode==2, outputGamma=mode==1 || mode==2;
    ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_PS,sample?1:2)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_texture_stage_state(d,1,0,SVGA3D_TS_GAMMA,floatBits(inputGamma?2.2f:1.0f))==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_OUTPUTGAMMA,floatBits(outputGamma?2.2f:1.0f))==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_draw(d,1,range.primType,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
    unsigned expected=mode==0?55:mode==1?188:128;
    bool correct=(pixels[5]>>24)==255;
    for (unsigned shift : {0u,8u,16u}) correct &= std::abs(int((pixels[5]>>shift)&255)-int(expected))<=1;
    if (!correct) printf("gamma mode=%u pixel=%08x expected channel=%u\n",mode,pixels[5],expected);
    ok &= correct;
  }
  // X8 surfaces must retain the forced-one alpha swizzle in their sRGB views.
  ok &= svga3_vlkn_surface_define(d,4,SVGA3D_SURFACE_HINT_TEXTURE,SVGA3D_X8R8G8B8,&texture,1)==SVGA3_VLKN_SUCCESS;
  texel=0x00808080;
  ok &= svga3_vlkn_surface_dma_upload(d,4,0,nullptr,&texel,4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_texture(d,1,0,4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_texture_stage_state(d,1,0,SVGA3D_TS_GAMMA,floatBits(2.2f))==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_draw(d,1,range.primType,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
  for (unsigned i=0;i<16;++i) {
    bool matches=(pixels[i]>>24)==255;
    for (unsigned shift : {0u,8u,16u})
      matches &= std::abs(int((pixels[i]>>shift)&255)-55)<=1;
    if (!matches) printf("XRGB sRGB pixel[%u]=%08x expected RGB=55 +/-1, alpha=255\n",i,pixels[i]);
    ok &= matches;
  }
  const uint32_t colorPS[]{0xffff0300,31u|(2u<<24),0x8000000a,DST(1,0),1u|(2u<<24),DST(8,0),SRC(1,0),0xffff};
  ok &= svga3_vlkn_context_define_shader(d,1,3,SVGA3D_SHADERTYPE_PS,colorPS,sizeof(colorPS)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_PS,3)==SVGA3_VLKN_SUCCESS;
  const uint32_t relativeVS[]{0xfffe0300,31u|(2u<<24),0x80000000,DST(1,0),
    31u|(2u<<24),0x80000000,DST(6,0),31u|(2u<<24),0x8000000a,DST(6,1),
    46u|(2u<<24),0xb0010000,SRC(2,0),
    1u|(3u<<24),DST(6,1),SRC(2,1)|(1u<<13),0xb0000000,
    1u|(2u<<24),DST(6,0),SRC(1,0),
    81u|(5u<<24),DST(2,2),0,0x3f800000,0,0x3f800000,0xffff};
  ok &= svga3_vlkn_context_define_shader(d,1,4,SVGA3D_SHADERTYPE_VS,relativeVS,sizeof(relativeVS)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_VS,4)==SVGA3_VLKN_SUCCESS;
  uint32_t red[]{floatBits(1),0,0,floatBits(1)},blue[]{0,0,floatBits(1),floatBits(1)};
  ok &= svga3_vlkn_context_set_shader_const(d,1,2,SVGA3D_SHADERTYPE_VS,SVGA3D_CONST_TYPE_FLOAT,red)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader_const(d,1,3,SVGA3D_SHADERTYPE_VS,SVGA3D_CONST_TYPE_FLOAT,blue)==SVGA3_VLKN_SUCCESS;
  for (float offset : {1.2f,1.8f,-4.0f,65536.0f}) {
    uint32_t address[]{floatBits(offset),0,0,0};
    ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_VS,SVGA3D_CONST_TYPE_FLOAT,address)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_draw(d,1,range.primType,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
    uint32_t expected=offset==1.2f?0xff00ff00u:offset==1.8f?0xff0000ffu:0;
    if (pixels[5]!=expected) printf("relative offset=%g pixel=%08x expected=%08x\n",offset,pixels[5],expected);
    ok &= pixels[5]==expected;
  }
  // Pixel shader aL uses runtime loop parameters, including nonzero start and step.
  const uint32_t loopPS[]{0xffff0300,27u|(2u<<24),DST(15,0),SRC(7,0),
    1u|(3u<<24),DST(8,0),SRC(2,1)|(1u<<13),0xf0000800,29,0xffff};
  ok &= svga3_vlkn_context_define_shader(d,1,5,SVGA3D_SHADERTYPE_PS,loopPS,sizeof(loopPS)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_PS,5)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader_const(d,1,2,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,red)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader_const(d,1,3,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,blue)==SVGA3_VLKN_SUCCESS;
  for (uint32_t start : {1u,2u}) {
    uint32_t loop[]{1,start,1,0};
    ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_INT,loop)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_draw(d,1,range.primType,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
    uint32_t expected=start==1?0xffff0000u:0xff0000ffu;
    if (pixels[5]!=expected) printf("relative loop start=%u pixel=%08x expected=%08x\n",start,pixels[5],expected);
    ok &= pixels[5]==expected;
  }
  ok &= d->backend->flushCommandBuffer()==SVGA3_VLKN_SUCCESS;
  ok &= d->backend->validationErrors()==0 && d->backend->validationWarnings()==0;
  svga3_vlkn_device_destroy(d);
  printf("sRGB gamma and relative constant pixel regressions: %s\n",ok?"PASS":"FAIL");
  return ok;
}

static bool robust_index_regression() {
  Svga3VlknConfig cfg{}; cfg.enableValidationLayers = true;
  auto *d = svga3_vlkn_device_create(&cfg);
  if (!d) return false;
  bool ok = svga3_vlkn_context_create(d, 1) == SVGA3_VLKN_SUCCESS;
  SVGA3dSize target{4,4,1}, vertex{36,1,1}, index{12,1,1};
  ok &= svga3_vlkn_surface_define(d,1,0,SVGA3D_A8R8G8B8,&target,1) == SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_define(d,2,SVGA3D_SURFACE_HINT_VERTEXBUFFER,SVGA3D_BUFFER,&vertex,1) == SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_define(d,3,SVGA3D_SURFACE_HINT_INDEXBUFFER,SVGA3D_BUFFER,&index,1) == SVGA3_VLKN_SUCCESS;
  const float positions[]{-1,-1,0,3,-1,0,-1,3,0};
  uint32_t indices[]{UINT32_MAX, UINT32_MAX, UINT32_MAX};
  ok &= svga3_vlkn_surface_dma_upload(d,2,0,nullptr,positions,36) == SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_upload(d,3,0,nullptr,indices,12) == SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_target(d,1,SVGA3D_RT_COLOR0,1,0,0) == SVGA3_VLKN_SUCCESS;
  SVGA3dRect vp{0,0,4,4};
  ok &= svga3_vlkn_context_set_viewport(d,1,&vp) == SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_CULLMODE,SVGA3D_FACE_NONE) == SVGA3_VLKN_SUCCESS;
  SVGA3dVertexDecl decl{};
  decl.identity.type = SVGA3D_DECLTYPE_FLOAT3; decl.identity.usage = SVGA3D_DECLUSAGE_POSITION;
  decl.array = {2,0,12};
  SVGA3dPrimitiveRange range{}; range.primType = SVGA3D_PRIMITIVE_TRIANGLELIST;
  range.primitiveCount = 1; range.indexArray = {3,0,4}; range.indexWidth = 4;
  ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1) == SVGA3_VLKN_SUCCESS;
  uint32_t pixels[16]{};
  ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16) == SVGA3_VLKN_SUCCESS;
  indices[0]=0; indices[1]=1; indices[2]=2;
  ok &= svga3_vlkn_surface_dma_upload(d,3,0,nullptr,indices,12) == SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1) == SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16) == SVGA3_VLKN_SUCCESS;
  ok &= pixels[5] == 0xffffffff;
  SVGA3dRect scissor{1,1,2,2};
  ok &= svga3_vlkn_context_set_scissor_rect(d,1,&scissor)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_SCISSORTESTENABLE,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_clear(d,1,SVGA3D_CLEAR_COLOR,0xffff0000,1,0,nullptr,0)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
  for (unsigned y=0;y<4;++y) for (unsigned x=0;x<4;++x)
    ok &= pixels[y*4+x]==(x>=1 && x<3 && y>=1 && y<3 ? 0xffff0000u : 0xffffffffu);
  ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_SCISSORTESTENABLE,0)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_clear(d,1,SVGA3D_CLEAR_COLOR,0xff0000ff,1,0,nullptr,0)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
  for (auto pixel:pixels) ok &= pixel==0xff0000ff;
  SVGA3dZRange depthRange{0.25f,0.75f};
  ok &= svga3_vlkn_context_set_zrange(d,1,&depthRange)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_viewport(d,1,&vp)==SVGA3_VLKN_SUCCESS;
  auto viewport=d->contextMgr->getContext(1)->getViewport();
  ok &= viewport.minDepth==0.25f && viewport.maxDepth==0.75f;
  // D3D9 RSQ/POW take abs(base), including negative bases with fractional powers.
  for (uint32_t op : {7u,32u}) {
    std::vector<uint32_t> shader{0xffff0300,op | ((op==7?2u:3u)<<24),DST(0,31),SRC(2,0)};
    if (op==32) shader.push_back(SRC(2,1));
    shader.insert(shader.end(),{1u|(2u<<24),DST(8,0),SRC(0,31),0xffffu});
    ok &= svga3_vlkn_context_define_shader(d,1,7,SVGA3D_SHADERTYPE_PS,shader.data(),shader.size()) == SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_PS,7) == SVGA3_VLKN_SUCCESS;
    float base[4]{op==7?-4.0f:-0.25f,0,0,0}, power[4]{0.5f,0,0,0};
    ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<uint32_t*>(base)) == SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_shader_const(d,1,1,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<uint32_t*>(power)) == SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1) == SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16) == SVGA3_VLKN_SUCCESS;
    ok &= pixels[5] == 0x80808080;
  }
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_PS,SVGA3D_INVALID_ID)==SVGA3_VLKN_SUCCESS;
  if (d->backend->features().depthClamp) {
    float outside[9]; memcpy(outside,positions,sizeof(outside));
    outside[2]=outside[5]=outside[8]=2;
    ok &= svga3_vlkn_surface_dma_upload(d,2,0,nullptr,outside,36)==SVGA3_VLKN_SUCCESS;
    for (uint32_t clip : {1u,0u}) {
      ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_CLIPPING,clip)==SVGA3_VLKN_SUCCESS;
      ok &= svga3_vlkn_context_clear(d,1,SVGA3D_CLEAR_COLOR,0xff000000,1,0,nullptr,0)==SVGA3_VLKN_SUCCESS;
      ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS;
      ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
      ok &= pixels[5]==(clip?0xff000000u:0xffffffffu);
    }
    ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_CLIPPING,1)==SVGA3_VLKN_SUCCESS;
  }
  if (d->backend->features().wideLines) {
    const float line[]{-.25f,-1,0,-.25f,1,0,0,0,0};
    ok &= svga3_vlkn_surface_dma_upload(d,2,0,nullptr,line,36)==SVGA3_VLKN_SUCCESS;
    range.primType=SVGA3D_PRIMITIVE_LINELIST;
    unsigned narrow=0,wide=0;
    for (float width : {1.0f,3.0f}) {
      uint32_t bits; memcpy(&bits,&width,4);
      ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_LINEWIDTH,bits)==SVGA3_VLKN_SUCCESS;
      ok &= svga3_vlkn_context_clear(d,1,SVGA3D_CLEAR_COLOR,0xff000000,1,0,nullptr,0)==SVGA3_VLKN_SUCCESS;
      ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_LINELIST,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS;
      ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
      unsigned count=0; for (auto pixel:pixels) count+=pixel!=0xff000000;
      (width==1?narrow:wide)=count;
    }
    ok &= narrow>0 && wide>narrow;
  }
  // fxc ps_2_0 declares t0, v0 and v1 with identical usage tokens.
  ok &= svga3_vlkn_surface_dma_upload(d,2,0,nullptr,positions,36)==SVGA3_VLKN_SUCCESS;
  range.primType=SVGA3D_PRIMITIVE_TRIANGLELIST;
  const uint32_t semanticVS[]{0xfffe0300,
    31u|(2u<<24),0x80000000u,DST(1,0),
    31u|(2u<<24),0x80000000u,DST(6,0),
    31u|(2u<<24),0x8000000au,DST(6,1),
    31u|(2u<<24),0x80000005u,DST(6,2),
    31u|(2u<<24),0x8001000au,DST(6,3),
    1u|(2u<<24),DST(6,0),SRC(1,0),
    1u|(2u<<24),DST(6,1),SRC(2,1),
    1u|(2u<<24),DST(6,2),SRC(2,0),
    1u|(2u<<24),DST(6,3),SRC(2,2),0xffff};
  ok &= svga3_vlkn_context_define_shader(d,1,8,SVGA3D_SHADERTYPE_VS,semanticVS,sizeof(semanticVS)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_VS,8)==SVGA3_VLKN_SUCCESS;
  const float values[3][4]{{.25f,.75f,.5f,1},{1,0,0,1},{0,1,0,1}};
  for (unsigned i=0;i<3;++i) ok &= svga3_vlkn_context_set_shader_const(d,1,i,SVGA3D_SHADERTYPE_VS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<const uint32_t*>(values[i]))==SVGA3_VLKN_SUCCESS;
  for (unsigned selector=0;selector<3;++selector) {
    uint32_t shader[]{0xffff0200,
      31u|(2u<<24),0x80000000u,DST(1,0),
      31u|(2u<<24),0x80000000u,DST(3,0),
      31u|(2u<<24),0x80000000u,DST(1,1),
      1u|(2u<<24),DST(8,0),SRC(selector==0?3:1,selector==2?1:0),0xffff};
    ok &= svga3_vlkn_context_define_shader(d,1,9,SVGA3D_SHADERTYPE_PS,shader,sizeof(shader)/4)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_PS,9)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
    const uint32_t expected[]{0xff40bf80,0xffff0000,0xff00ff00};
    ok &= pixels[5]==expected[selector];
  }
  // TANGENT is a vertex input, while unsupported tangent interpolators fail closed.
  SVGA3dSize tangentSize{48,1,1};
  float tangents[12]; for (unsigned i=0;i<3;++i) memcpy(tangents+i*4,values[0],16);
  ok &= svga3_vlkn_surface_define(d,4,SVGA3D_SURFACE_HINT_VERTEXBUFFER,SVGA3D_BUFFER,&tangentSize,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_upload(d,4,0,nullptr,tangents,48)==SVGA3_VLKN_SUCCESS;
  const uint32_t tangentVS[]{0xfffe0300,
    31u|(2u<<24),0x80000000u,DST(1,0),
    31u|(2u<<24),0x80000006u,DST(1,1),
    31u|(2u<<24),0x80000000u,DST(6,0),
    31u|(2u<<24),0x8000000au,DST(6,1),
    1u|(2u<<24),DST(6,0),SRC(1,0),1u|(2u<<24),DST(6,1),SRC(1,1),0xffff};
  ok &= svga3_vlkn_context_define_shader(d,1,10,SVGA3D_SHADERTYPE_VS,tangentVS,sizeof(tangentVS)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_VS,10)==SVGA3_VLKN_SUCCESS;
  const uint32_t colorPS[]{0xffff0300,31u|(2u<<24),0x8000000au,DST(1,0),1u|(2u<<24),DST(8,0),SRC(1,0),0xffff};
  ok &= svga3_vlkn_context_define_shader(d,1,11,SVGA3D_SHADERTYPE_PS,colorPS,sizeof(colorPS)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_PS,11)==SVGA3_VLKN_SUCCESS;
  SVGA3dVertexDecl tangentDecls[2]{decl,{}};
  tangentDecls[1].identity.type=SVGA3D_DECLTYPE_FLOAT4; tangentDecls[1].identity.usage=SVGA3D_DECLUSAGE_TANGENT;
  tangentDecls[1].array={4,0,16};
  ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,tangentDecls,2,&range,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS && pixels[5]==0xff40bf80;
  SVGA3dSize textureSize{1,1,1}; uint32_t red=0xffff0000;
  ok &= svga3_vlkn_surface_define(d,5,SVGA3D_SURFACE_HINT_TEXTURE,SVGA3D_A8R8G8B8,&textureSize,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_upload(d,5,0,nullptr,&red,4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_texture(d,1,0,5)==SVGA3_VLKN_SUCCESS;
  std::vector<uint32_t> colorVS(std::begin(tangentVS),std::end(tangentVS)); colorVS[5]=0x8000000au;
  ok &= svga3_vlkn_context_define_shader(d,1,12,SVGA3D_SHADERTYPE_VS,colorVS.data(),colorVS.size())==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_VS,12)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_PS,SVGA3D_INVALID_ID)==SVGA3_VLKN_SUCCESS;
  tangentDecls[1].identity.usage=SVGA3D_DECLUSAGE_COLOR;
  for (uint32_t op : {uint32_t(SVGA3D_TC_MODULATE),uint32_t(SVGA3D_TC_DISABLE)}) {
    ok &= svga3_vlkn_context_set_texture_stage_state(d,1,0,SVGA3D_TS_COLOROP,op)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,tangentDecls,2,&range,1)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
    if (pixels[5]!=(op==SVGA3D_TC_MODULATE ? 0xff400000u : 0xff40bf80u)) printf("combiner op=%u pixel=%08x\n",op,pixels[5]);
    ok &= pixels[5]==(op==SVGA3D_TC_MODULATE ? 0xff400000u : 0xff40bf80u);
  }
  const uint32_t runtimePS[]{0xffff0300,
    1u|(2u<<24),DST(0,0),SRC(2,1),
    27u|(2u<<24),DST(15,0),SRC(7,0),
    2u|(3u<<24),DST(0,0),SRC(0,0),SRC(2,0),29,
    40u|(1u<<24),SRC(14,0),
    1u|(2u<<24),DST(8,0),SRC(0,0),42,
    1u|(2u<<24),DST(8,0),SRC(2,2),43,0xffff};
  ok &= svga3_vlkn_context_define_shader(d,1,13,SVGA3D_SHADERTYPE_PS,runtimePS,sizeof(runtimePS)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_PS,13)==SVGA3_VLKN_SUCCESS;
  const float loopColors[3][4]{{.25f,0,0,0},{0,0,0,1},{0,0,1,1}};
  for (unsigned i=0;i<3;++i) ok &= svga3_vlkn_context_set_shader_const(d,1,i,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<const uint32_t*>(loopColors[i]))==SVGA3_VLKN_SUCCESS;
  for (unsigned attempt=0;attempt<3;++attempt) {
    uint32_t parameters[4]{attempt==2?2u:3u,0,1,0},boolean[4]{attempt==1?0u:1u,0,0,0};
    ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_INT,parameters)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_BOOL,boolean)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,tangentDecls,2,&range,1)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
    uint32_t expected[]{0xffbf0000,0xff0000ff,0xff800000};
    if (pixels[5]!=expected[attempt]) printf("runtime int/bool attempt=%u pixel=%08x\n",attempt,pixels[5]);
    ok &= pixels[5]==expected[attempt];
  }
  const uint32_t biasPS[]{0xffff0300,1u|(2u<<24),DST(8,0),SRC(2,0),0xffff};
  ok &= svga3_vlkn_context_define_shader(d,1,14,SVGA3D_SHADERTYPE_PS,biasPS,sizeof(biasPS)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_PS,14)==SVGA3_VLKN_SUCCESS;
  SVGA3dZRange fullDepth{0,1};
  ok &= svga3_vlkn_context_set_zrange(d,1,&fullDepth)==SVGA3_VLKN_SUCCESS;
  const float coplanar[]{-1,-1,.5f,3,-1,.5f,-1,3,.5f};
  ok &= svga3_vlkn_surface_dma_upload(d,2,0,nullptr,coplanar,sizeof(coplanar))==SVGA3_VLKN_SUCCESS;
  auto setBias=[&](SVGA3dRenderStateName state,float value) { uint32_t bits; memcpy(&bits,&value,4); return svga3_vlkn_context_set_render_state(d,1,state,bits)==SVGA3_VLKN_SUCCESS; };
  for (auto state:{SVGA3D_RS_DEPTHBIAS,SVGA3D_RS_SLOPESCALEDEPTHBIAS}) {
    ok &= setBias(state,0);
    for (float invalid:{std::numeric_limits<float>::infinity(),-std::numeric_limits<float>::infinity(),std::numeric_limits<float>::quiet_NaN()}) {
      uint32_t bits; memcpy(&bits,&invalid,sizeof(bits));
      ok &= svga3_vlkn_context_set_render_state(d,1,state,bits)==SVGA3_VLKN_ERROR_INVALID_PARAM;
      uint32_t retained=1;
      ok &= d->contextMgr->getContext(1)->getRenderState(state,&retained)==SVGA3_VLKN_SUCCESS && retained==0;
    }
  }
  for (auto format:{SVGA3D_Z_D16,SVGA3D_Z_D24S8}) {
    ok &= svga3_vlkn_surface_define(d,15,SVGA3D_SURFACE_HINT_DEPTHSTENCIL,format,&target,1)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_render_target(d,1,SVGA3D_RT_DEPTH,15,0,0)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_ZENABLE,1)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_ZWRITEENABLE,1)==SVGA3_VLKN_SUCCESS;
    ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_ZFUNC,SVGA3D_CMP_LESS)==SVGA3_VLKN_SUCCESS;
    ok &= setBias(SVGA3D_RS_DEPTHBIAS,0);
    ok &= setBias(SVGA3D_RS_SLOPESCALEDEPTHBIAS,0);
    ok &= svga3_vlkn_context_clear(d,1,static_cast<SVGA3dClearFlag>(SVGA3D_CLEAR_COLOR|SVGA3D_CLEAR_DEPTH),0,1,0,nullptr,0)==SVGA3_VLKN_SUCCESS;
    const float biases[]{0,0,-.001f,.001f,0,-.002f};
    for (unsigned attempt=0;attempt<6;++attempt) {
      float color[4]{attempt==0?1.f:0.f,0,attempt==0?0.f:1.f,1};
      ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<uint32_t*>(color))==SVGA3_VLKN_SUCCESS;
      ok &= setBias(SVGA3D_RS_DEPTHBIAS,biases[attempt]);
      ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,tangentDecls,2,&range,1)==SVGA3_VLKN_SUCCESS;
      ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
      uint32_t expected=attempt>=2?0xff0000ffu:0xffff0000u;
      if (pixels[5]!=expected) printf("depth bias format=%u attempt=%u pixel=%08x\n",format,attempt,pixels[5]);
      ok &= pixels[5]==expected;
    }
    // Both draws remain queued: the first, larger negative offset must win.
    ok &= svga3_vlkn_context_clear(d,1,static_cast<SVGA3dClearFlag>(SVGA3D_CLEAR_COLOR|SVGA3D_CLEAR_DEPTH),0,1,0,nullptr,0)==SVGA3_VLKN_SUCCESS;
    for (unsigned attempt=0;attempt<2;++attempt) {
      float color[4]{attempt==0?1.f:0.f,0,attempt==0?0.f:1.f,1};
      ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<uint32_t*>(color))==SVGA3_VLKN_SUCCESS;
      ok &= setBias(SVGA3D_RS_DEPTHBIAS,attempt==0?-.002f:-.001f);
      ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,tangentDecls,2,&range,1)==SVGA3_VLKN_SUCCESS;
    }
    ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS && pixels[5]==0xffff0000u;
    // Verify the normalized offset's magnitude by reading actual stored depth.
    uint32_t depthPixels[16]{};
    ok &= svga3_vlkn_surface_dma_download(d,15,0,nullptr,depthPixels,format==SVGA3D_Z_D16?8:16)==SVGA3_VLKN_SUCCESS;
    float storedDepth=format==SVGA3D_Z_D16 ? reinterpret_cast<uint16_t*>(depthPixels)[5]/65535.f : (depthPixels[5]>>8)/16777215.f;
    if (!(storedDepth>.4979f && storedDepth<.4981f)) printf("normalized depth bias format=%u depth=%g expected=.498\n",format,storedDepth);
    ok &= storedDepth>.4979f && storedDepth<.4981f;
    // A sloping triangle exercises positive and negative slope factors.
    const float sloped[]{-1,-1,.25f,3,-1,1.25f,-1,3,.25f};
    ok &= svga3_vlkn_surface_dma_upload(d,2,0,nullptr,sloped,sizeof(sloped))==SVGA3_VLKN_SUCCESS;
    ok &= setBias(SVGA3D_RS_DEPTHBIAS,0);
    ok &= svga3_vlkn_context_clear(d,1,static_cast<SVGA3dClearFlag>(SVGA3D_CLEAR_COLOR|SVGA3D_CLEAR_DEPTH),0,1,0,nullptr,0)==SVGA3_VLKN_SUCCESS;
    for (unsigned attempt=0;attempt<3;++attempt) {
      float color[4]{attempt==0?1.f:0.f,0,attempt==0?0.f:1.f,1};
      ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<uint32_t*>(color))==SVGA3_VLKN_SUCCESS;
      ok &= setBias(SVGA3D_RS_SLOPESCALEDEPTHBIAS,attempt==0?0.f:attempt==1?1.f:-1.f);
      ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,tangentDecls,2,&range,1)==SVGA3_VLKN_SUCCESS;
      ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS;
      ok &= pixels[5]==(attempt==2?0xff0000ffu:0xffff0000u);
    }
    ok &= setBias(SVGA3D_RS_SLOPESCALEDEPTHBIAS,0);
    ok &= svga3_vlkn_surface_dma_upload(d,2,0,nullptr,coplanar,sizeof(coplanar))==SVGA3_VLKN_SUCCESS;
    ok &= setBias(SVGA3D_RS_DEPTHBIAS,std::numeric_limits<float>::max());
    ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,tangentDecls,2,&range,1)==SVGA3_VLKN_ERROR_INVALID_PARAM;
    ok &= setBias(SVGA3D_RS_DEPTHBIAS,0);
  }
  ok &= svga3_vlkn_surface_define(d,15,SVGA3D_SURFACE_HINT_DEPTHSTENCIL,SVGA3D_Z_D32,&target,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_target(d,1,SVGA3D_RT_DEPTH,15,0,0)==SVGA3_VLKN_SUCCESS;
  ok &= setBias(SVGA3D_RS_DEPTHBIAS,-.001f);
  ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,tangentDecls,2,&range,1)==SVGA3_VLKN_ERROR_INVALID_PARAM;
  ok &= setBias(SVGA3D_RS_DEPTHBIAS,0);
  ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,tangentDecls,2,&range,1)==SVGA3_VLKN_SUCCESS;
  // Without a depth attachment, a nonzero bias must not prevent color draws.
  ok &= svga3_vlkn_context_set_render_target(d,1,SVGA3D_RT_DEPTH,SVGA3D_INVALID_ID,0,0)==SVGA3_VLKN_SUCCESS;
  ok &= setBias(SVGA3D_RS_DEPTHBIAS,-.001f);
  ok &= setBias(SVGA3D_RS_SLOPESCALEDEPTHBIAS,-1.f);
  ok &= svga3_vlkn_context_clear(d,1,SVGA3D_CLEAR_COLOR,0,1,0,nullptr,0)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_draw(d,1,SVGA3D_PRIMITIVE_TRIANGLELIST,tangentDecls,2,&range,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels,16)==SVGA3_VLKN_SUCCESS && pixels[5]==0xff0000ffu;
  d->contextMgr->clear(); d->surfaceMgr->clear();
  d->backend->shutdown();
  ok &= !d->backend->validationErrors() && !d->backend->validationWarnings();
  svga3_vlkn_device_destroy(d);
  printf("out-of-range indices followed by valid rendering: %s\n",ok?"PASS":"FAIL");
  return ok;
}
static bool staging_wrap_regression() {
  Svga3VlknConfig cfg{};
  cfg.apiVersion = VK_API_VERSION_1_1;
  cfg.enableValidationLayers = true;
  cfg.stagingBufferSize = 128;
  auto *d = svga3_vlkn_device_create(&cfg);
  if (!d) return false;
  bool ok = svga3_vlkn_context_create(d, 1) == SVGA3_VLKN_SUCCESS;
  SVGA3dSize size{4, 4, 1};
  for (unsigned sid = 1; sid <= 3; ++sid)
    ok &= svga3_vlkn_surface_define(d, sid, SVGA3D_SURFACE_HINT_TEXTURE,
                                   SVGA3D_A8R8G8B8, &size, 1) == SVGA3_VLKN_SUCCESS;
  // Two uploads fill the arena; the third must retire them before reusing it.
  for (unsigned sid = 1; sid <= 3; ++sid) {
    uint32_t pixels[16];
    for (auto &pixel : pixels) pixel = 0xff000000u | sid * 0x123456u;
    ok &= svga3_vlkn_surface_dma_upload(d, sid, 0, nullptr, pixels, 16) == SVGA3_VLKN_SUCCESS;
    ok &= d->backend->recordingSerial() > d->backend->completedSubmissionSerial();
  }
  for (unsigned sid = 1; sid <= 3; ++sid) {
    uint32_t pixels[16]{};
    ok &= svga3_vlkn_surface_dma_download(d, sid, 0, nullptr, pixels, 16) == SVGA3_VLKN_SUCCESS;
    for (auto pixel : pixels) ok &= pixel == (0xff000000u | sid * 0x123456u);
  }
  // Initialization must preserve queued texture data even when no arena space remains.
  for (unsigned sid = 1; sid <= 2; ++sid) {
    uint32_t pixels[16];
    for (auto &pixel : pixels) pixel = 0xffabcdefu + sid;
    ok &= svga3_vlkn_surface_dma_upload(d, sid, 0, nullptr, pixels, 16) == SVGA3_VLKN_SUCCESS;
  }
  ok &= svga3_vlkn_context_create(d, 2) == SVGA3_VLKN_SUCCESS;
  for (unsigned sid = 1; sid <= 2; ++sid) {
    uint32_t pixels[16]{};
    ok &= svga3_vlkn_surface_dma_download(d, sid, 0, nullptr, pixels, 16) == SVGA3_VLKN_SUCCESS;
    for (auto pixel : pixels) ok &= pixel == 0xffabcdefu + sid;
  }
  d->contextMgr->clear();
  d->surfaceMgr->clear();
  ok &= d->backend->waitIdle() == SVGA3_VLKN_SUCCESS;
  d->backend->shutdown();
  ok &= d->backend->validationErrors() == 0 && d->backend->validationWarnings() == 0;
  svga3_vlkn_device_destroy(d);
  printf("staging wrap and context initialization: %s\n", ok ? "PASS" : "FAIL");
  return ok;
}
// Block-summarized index bounds match a brute-force scan of the buffer's
// current contents after every kind of write, resize and ID reuse.
// Changing the index width resets the summaries, so each width runs alone;
// otherwise stale blocks would be discarded before they could be used.
static bool index_bounds_regression(uint32_t eb) {
  using Bounds=svga3_vlkn::VlknSurface::IndexBounds;
  Svga3VlknConfig cfg{};cfg.enableValidationLayers=true;
  auto *d=svga3_vlkn_device_create(&cfg);if(!d)return false;
  bool ok=true;
  constexpr uint32_t bytes=64*1024,sid=7,other=8;
  uint32_t seed=12345;
  auto next=[&]{seed=seed*1103515245u+12345u;return seed>>8;};
  std::vector<uint8_t> data(bytes),source(bytes);
  auto randomize=[&](std::vector<uint8_t> &v){
    for(auto &b:v)b=uint8_t(next());
    // Sprinkle restart values of both widths, including runs of them.
    for(int i=0;i<400;++i){uint32_t at=next()%(bytes-8)&~3u;memset(&v[at],0xff,(next()&1)?2:4);}
    memset(&v[4096],0xff,2048);
  };
  auto define=[&](uint32_t id){SVGA3dSize size{bytes,1,1};
    return svga3_vlkn_surface_define(d,id,SVGA3D_SURFACE_HINT_INDEXBUFFER,SVGA3D_BUFFER,&size,1)==SVGA3_VLKN_SUCCESS;};
  auto upload=[&](uint32_t id,const std::vector<uint8_t> &v,uint32_t at,uint32_t size){
    SVGA3dBox box{at,0,0,size,1,1};
    return svga3_vlkn_surface_dma_upload(d,id,0,&box,&v[at],size)==SVGA3_VLKN_SUCCESS;};
  auto check=[&](const char *what,uint32_t first,uint32_t count,bool restart){
    Bounds want{},got{};
    const uint32_t cut=eb==2?0xffffu:0xffffffffu;
    for(uint32_t i=0;i<count;++i){uint32_t v=0;memcpy(&v,&data[(first+i)*eb],eb);
      if(restart&&v==cut)continue;
      want.minimum=std::min(want.minimum,v);want.maximum=std::max(want.maximum,v);want.hasIndices=true;}
    const auto st=d->surfaceMgr->getSurface(sid)->indexBounds(first*eb,count,eb,restart,got);
    if(st==SVGA3_VLKN_SUCCESS&&got.hasIndices==want.hasIndices&&got.minimum==want.minimum&&got.maximum==want.maximum)return true;
    printf("index bounds mismatch after %s: eb=%u first=%u count=%u restart=%d got=%u..%u/%d want=%u..%u/%d\n",
           what,eb,first,count,restart,got.minimum,got.maximum,got.hasIndices,want.minimum,want.maximum,want.hasIndices);
    return false;
  };
  // Every block, the whole buffer and random ranges. Running it before and
  // after a change also leaves every block cached for the next one.
  const uint32_t elements=bytes/eb;
  auto verify=[&](const char *what,int ranges){
    for(const bool restart:{false,true}){
      if(!check(what,0,elements,restart))return false;
      for(uint32_t block=0;block<elements;block+=256)if(!check(what,block,256,restart))return false;
    }
    for(int i=0;i<ranges;++i){
      uint32_t first=next()%elements;
      if(i%5==0)first=0;        // shared buffer drawn from its start
      if(i%11==0)first=4096/eb; // inside the all-restart run
      const uint32_t count=std::min(1+next()%((i&7)==0?elements:2048),elements-first);
      if(!check(what,first,count,next()&1))return false;
    }
    return true;
  };
  randomize(data);randomize(source);
  ok &= define(sid)&&define(other)&&upload(sid,data,0,bytes)&&upload(other,source,0,bytes)&&verify("full upload",3000);

  // Partial writes, including one byte at block edges and hinted uploads
  // while a recorded draw still owns the old allocation.
  for(int i=0;ok&&i<64;++i){
    const uint32_t size=i%4?1+next()%700:1,at=i%4?next()%(bytes-size):(next()%128)*512+(i%8?511:0);
    for(uint32_t b=0;b<size;++b)data[at+b]=uint8_t(next());
    auto *surface=d->surfaceMgr->getSurface(sid);
    if(i%3==0){d->backend->getActiveCommandBuffer();surface->markBoundForDraw(d->backend->recordingSerial());}
    surface->setUploadHints(false,i%6==0);
    ok &= upload(sid,data,at,size);surface->setUploadHints(false,false);
    ok = ok&&verify("partial upload",20);
  }
  if(ok){ // Discard while a draw is pending replaces the allocation.
    randomize(data);
    d->backend->getActiveCommandBuffer();
    auto *surface=d->surfaceMgr->getSurface(sid);
    surface->markBoundForDraw(d->backend->recordingSerial());
    surface->setUploadHints(true,false);
    ok &= upload(sid,data,0,bytes);surface->setUploadHints(false,false);
    ok = ok&&verify("discarding upload",100);
  }
  auto copy=[&](uint32_t from,const std::vector<uint8_t> &v,uint32_t src,uint32_t dst,uint32_t size){
    const std::vector<uint8_t> moved(v.begin()+src,v.begin()+src+size);
    std::copy(moved.begin(),moved.end(),data.begin()+dst);
    const SVGA3dCopyBox box{dst,0,0,size,1,1,src,0,0};
    return d->surfaceMgr->copy(from,sid,&box,1)==SVGA3_VLKN_SUCCESS;
  };
  ok = ok&&copy(other,source,1000,30000,5000)&&verify("GPU copy from another buffer",100);
  ok = ok&&copy(sid,data,0,40000,3000)&&verify("GPU copy within the buffer",100);
  ok = ok&&copy(sid,data,2000,2300,9000)&&verify("overlapping copy within the buffer",100);

  // Growing the allocation (legacy draws do this) must resize the summaries.
  if(ok){
    auto *surface=d->surfaceMgr->getSurface(sid);
    const size_t before=surface->bufferSize();
    ok &= surface->ensureBufferSize(before*4)==SVGA3_VLKN_SUCCESS&&surface->bufferSize()>=before*4;
    ok = ok&&verify("buffer growth",100);
    Bounds all{},tail{},past{};
    const uint32_t grown=uint32_t(surface->bufferSize()/eb);
    ok = ok&&surface->indexBounds(0,grown,eb,false,all)==SVGA3_VLKN_SUCCESS&&all.hasIndices&&all.minimum==0;
    ok = ok&&surface->indexBounds((grown-512)*eb,512,eb,false,tail)==SVGA3_VLKN_SUCCESS&&
         tail.hasIndices&&tail.minimum==0&&tail.maximum==0;
    ok = ok&&surface->indexBounds((grown-1)*eb,2,eb,false,past)!=SVGA3_VLKN_SUCCESS;
  }
  // The same bytes read at the other width, then back again.
  for(int i=0;ok&&i<2;++i){
    Bounds otherWidth{};const uint32_t w=6-eb;
    uint32_t low=UINT32_MAX,high=0;
    for(uint32_t at=0;at<bytes;at+=w){uint32_t v=0;memcpy(&v,&data[at],w);low=std::min(low,v);high=std::max(high,v);}
    ok &= d->surfaceMgr->getSurface(sid)->indexBounds(0,bytes/w,w,false,otherWidth)==SVGA3_VLKN_SUCCESS&&
          otherWidth.minimum==low&&otherWidth.maximum==high;
    ok = ok&&verify("index width change",20);
  }
  // A reused ID starts with no summaries, by redefinition or destruction.
  randomize(data);
  ok = ok&&define(sid)&&upload(sid,data,0,bytes)&&verify("redefinition",100);
  randomize(data);
  ok = ok&&svga3_vlkn_surface_destroy(d,sid)==SVGA3_VLKN_SUCCESS&&define(sid)&&upload(sid,data,0,bytes)&&verify("ID reuse",100);
  d->contextMgr->clear();d->surfaceMgr->clear();d->backend->shutdown();
  ok &= !d->backend->validationErrors();
  svga3_vlkn_device_destroy(d);
  printf("%u-byte index bounds follow uploads, copies, growth and ID reuse: %s\n",eb,ok?"PASS":"FAIL");
  return ok;
}
static PFN_vkAllocateMemory realAllocateMemory;
static unsigned allocationCount;
static VkResult VKAPI_CALL countAllocateMemory(VkDevice device, const VkMemoryAllocateInfo *info,
                                              const VkAllocationCallbacks *callbacks, VkDeviceMemory *memory) {
  ++allocationCount;
  return realAllocateMemory(device, info, callbacks, memory);
}
static void countAllocations(Svga3VlknDevice *d) {
  realAllocateMemory = d->backend->dispatch().vkAllocateMemory;
  d->backend->dispatch().vkAllocateMemory = countAllocateMemory;
  allocationCount = 0;
}
// Each draw reads the same vertices and indices from large buffers that are
// changed between draws, by a small upload or by resending every byte. Every
// draw must see its own contents, without a new allocation per update.
static bool interleaved_update_regression() {
  Svga3VlknConfig cfg{}; cfg.enableValidationLayers=true;
  auto *d=svga3_vlkn_device_create(&cfg); if (!d) return false;
  constexpr uint32_t columns=16, bytes=1024*1024; // too large for prefersBufferRename()
  bool ok=svga3_vlkn_context_create(d,1)==SVGA3_VLKN_SUCCESS;
  SVGA3dSize target{columns,4,1}, buffer{bytes,1,1};
  ok &= svga3_vlkn_surface_define(d,1,SVGA3D_SURFACE_HINT_RENDERTARGET,SVGA3D_A8R8G8B8,&target,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_define(d,2,SVGA3D_SURFACE_HINT_VERTEXBUFFER,SVGA3D_BUFFER,&buffer,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_define(d,3,SVGA3D_SURFACE_HINT_INDEXBUFFER,SVGA3D_BUFFER,&buffer,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_target(d,1,SVGA3D_RT_COLOR0,1,0,0)==SVGA3_VLKN_SUCCESS;
  SVGA3dRect viewport{0,0,columns,4};
  ok &= svga3_vlkn_context_set_viewport(d,1,&viewport)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_render_state(d,1,SVGA3D_RS_CULLMODE,SVGA3D_FACE_NONE)==SVGA3_VLKN_SUCCESS;
  const uint32_t vs[]{0xfffe0300,31u|(2u<<24),0x80000000,DST(1,0),
    31u|(2u<<24),0x80000000,DST(6,0),1u|(2u<<24),DST(6,0),SRC(1,0),0xffff};
  const uint32_t ps[]{0xffff0300,1u|(2u<<24),DST(8,0),SRC(2,0),0xffff};
  ok &= svga3_vlkn_context_define_shader(d,1,1,SVGA3D_SHADERTYPE_VS,vs,sizeof(vs)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_define_shader(d,1,1,SVGA3D_SHADERTYPE_PS,ps,sizeof(ps)/4)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_VS,1)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_context_set_shader(d,1,SVGA3D_SHADERTYPE_PS,1)==SVGA3_VLKN_SUCCESS;
  SVGA3dVertexDecl decl{}; decl.identity.type=SVGA3D_DECLTYPE_FLOAT3; decl.identity.usage=SVGA3D_DECLUSAGE_POSITION; decl.array={2,0,12};
  SVGA3dPrimitiveRange range{}; range.primType=SVGA3D_PRIMITIVE_TRIANGLELIST;
  range.primitiveCount=2; range.indexArray={3,0,4}; range.indexWidth=4;
  std::vector<uint8_t> vertices(bytes), indices(bytes);
  for (uint32_t i=0;i<bytes;++i) { vertices[i]=uint8_t(i*31); indices[i]=uint8_t(i*17); }
  SVGA3dBox all{0,0,0,bytes,1,1};
  ok &= svga3_vlkn_surface_dma_upload(d,2,0,&all,vertices.data(),bytes)==SVGA3_VLKN_SUCCESS;
  ok &= svga3_vlkn_surface_dma_upload(d,3,0,&all,indices.data(),bytes)==SVGA3_VLKN_SUCCESS;
  for (const bool resendAll : {false,true}) {
    ok &= svga3_vlkn_context_clear(d,1,SVGA3D_CLEAR_COLOR,0,1,0,nullptr,0)==SVGA3_VLKN_SUCCESS;
    for (uint32_t i=0;i<columns;++i) {
      const float left=-1+2.0f*i/columns, right=left+2.0f/columns;
      const float corners[4][3]{{left,-1,0},{right,-1,0},{right,1,0},{left,1,0}};
      // Alternate where the quad's vertices live, so stale indices would miss it.
      const uint32_t base=i%2*64, quad[]{base,base+1,base+2,base,base+2,base+3};
      memcpy(vertices.data()+base*12,corners,sizeof(corners));
      memcpy(indices.data(),quad,sizeof(quad));
      if (i==1) countAllocations(d);
      SVGA3dBox vertexBox=resendAll?all:SVGA3dBox{base*12,0,0,sizeof(corners),1,1};
      SVGA3dBox indexBox=resendAll?all:SVGA3dBox{0,0,0,sizeof(quad),1,1};
      ok &= svga3_vlkn_surface_dma_upload(d,2,0,&vertexBox,vertices.data()+vertexBox.x,vertexBox.w)==SVGA3_VLKN_SUCCESS;
      ok &= svga3_vlkn_surface_dma_upload(d,3,0,&indexBox,indices.data(),indexBox.w)==SVGA3_VLKN_SUCCESS;
      const float color[]{(i%3)/2.0f,(i%5)/4.0f,1.0f,1.0f};
      ok &= svga3_vlkn_context_set_shader_const(d,1,0,SVGA3D_SHADERTYPE_PS,SVGA3D_CONST_TYPE_FLOAT,reinterpret_cast<const uint32_t*>(color))==SVGA3_VLKN_SUCCESS;
      ok &= svga3_vlkn_context_draw(d,1,range.primType,&decl,1,&range,1)==SVGA3_VLKN_SUCCESS;
    }
    d->backend->dispatch().vkAllocateMemory=realAllocateMemory;
    const unsigned allocations=allocationCount;
    std::vector<uint32_t> pixels(columns*4);
    ok &= svga3_vlkn_surface_dma_download(d,1,0,nullptr,pixels.data(),columns*4)==SVGA3_VLKN_SUCCESS;
    unsigned wrong=0;
    for (uint32_t at=0;at<pixels.size();++at) {
      const uint32_t i=at%columns, expected[]{255,(i%5)*255/4,(i%3)*255/2};
      for (unsigned c=0;c<3;++c) wrong += std::abs(int(pixels[at]>>(8*c)&255)-int(expected[c]))>1;
    }
    std::vector<uint8_t> read(bytes);
    ok &= svga3_vlkn_surface_dma_download(d,2,0,&all,read.data(),bytes)==SVGA3_VLKN_SUCCESS && read==vertices;
    ok &= svga3_vlkn_surface_dma_download(d,3,0,&all,read.data(),bytes)==SVGA3_VLKN_SUCCESS && read==indices;
    /* Uncached memory is too slow to compare, so a full resend renames there. */
    const bool mayAllocate=resendAll && !d->backend->hasCachedBufferMemory();
    if (wrong || (allocations && !mayAllocate))
      printf("interleaved updates (resend all=%d): %u wrong channels, %u allocations\n",resendAll,wrong,allocations);
    ok &= !wrong && (!allocations || mayAllocate);
  }
  d->contextMgr->clear(); d->surfaceMgr->clear(); d->backend->shutdown();
  ok &= !d->backend->validationErrors() && !d->backend->validationWarnings();
  svga3_vlkn_device_destroy(d);
  printf("small updates between draws: %s\n",ok?"PASS":"FAIL");
  return ok;
}
// Random uploads against a reference copy, with pending GPU use, a small
// staging buffer and submissions at random points. The CPU's view and the
// GPU's own copy must both match after every step.
static bool pending_update_regression(size_t stagingBytes, uint32_t bytes) {
  using Bounds=svga3_vlkn::VlknSurface::IndexBounds;
  Svga3VlknConfig cfg{};cfg.enableValidationLayers=true;cfg.stagingBufferSize=stagingBytes;
  auto *d=svga3_vlkn_device_create(&cfg);if(!d)return false;
  bool ok=true;
  SVGA3dSize size{bytes,1,1};
  for(uint32_t sid:{1u,2u,3u})
    ok &= svga3_vlkn_surface_define(d,sid,SVGA3D_SURFACE_HINT_VERTEXBUFFER,SVGA3D_BUFFER,&size,1)==SVGA3_VLKN_SUCCESS;
  uint32_t seed=99;
  auto next=[&]{seed=seed*1103515245u+12345u;return seed>>8;};
  std::vector<uint8_t> want(bytes),got(bytes);
  auto *surface=d->surfaceMgr->getSurface(1);
  auto upload=[&](uint32_t at,uint32_t count,bool resendAll){
    SVGA3dBox box{resendAll?0:at,0,0,resendAll?bytes:count,1,1};
    return svga3_vlkn_surface_dma_upload(d,1,0,&box,want.data()+box.x,box.w)==SVGA3_VLKN_SUCCESS;};
  // Stands in for a draw: the GPU reads a range, or all of it, as of now.
  std::vector<uint8_t> drawn;uint32_t drawnAt=0;
  auto bind=[&](bool ranged){
    const auto cb=d->backend->getActiveCommandBuffer();const uint64_t serial=d->backend->recordingSerial();
    const uint32_t count=ranged?1+next()%30000:bytes,at=next()%(bytes-count+1);
    if(drawn.empty()){
      const VkBufferCopy region{at,at,count};auto *reader=d->surfaceMgr->getSurface(3);
      d->backend->dispatch().vkCmdCopyBuffer(cb,surface->buffer(),reader->buffer(),1,&region);
      d->backend->recordHostReadBarrier(cb,reader->buffer(),at,count);
      drawnAt=at;drawn.assign(want.begin()+at,want.begin()+at+count);
    }
    if(ranged)surface->markBoundRangeForDraw(serial,at,count);else surface->markBoundForDraw(serial);};
  auto drawView=[&]{
    if(drawn.empty())return true;
    const auto *reader=static_cast<const uint8_t*>(d->surfaceMgr->getSurface(3)->bufferMapped());
    const bool same=d->backend->waitIdle()==SVGA3_VLKN_SUCCESS&&!memcmp(reader+drawnAt,drawn.data(),drawn.size());
    drawn.clear();return same;};
  auto cpuView=[&]{
    SVGA3dBox box{0,0,0,bytes,1,1};
    return svga3_vlkn_surface_dma_download(d,1,0,&box,got.data(),bytes)==SVGA3_VLKN_SUCCESS&&got==want;};
  auto gpuView=[&]{
    const SVGA3dCopyBox box{0,0,0,bytes,1,1,0,0,0};
    SVGA3dBox whole{0,0,0,bytes,1,1};
    return d->surfaceMgr->copy(1,2,&box,1)==SVGA3_VLKN_SUCCESS&&
           svga3_vlkn_surface_dma_download(d,2,0,&whole,got.data(),bytes)==SVGA3_VLKN_SUCCESS&&got==want;};
  for(auto &b:want)b=uint8_t(next());
  ok = ok&&upload(0,bytes,true)&&cpuView()&&gpuView();

  // Reading back a pending update must not wait for the GPU.
  bind(false);
  const uint64_t completed=d->backend->completedSubmissionSerial();
  memset(want.data()+5000,0x5a,777);
  ok = ok&&upload(5000,777,false)&&cpuView()&&d->backend->completedSubmissionSerial()==completed;
  // An unsynchronized upload still has to follow the pending one it overlaps.
  surface->setUploadHints(false,true);
  memset(want.data()+5100,0xa5,100);
  ok = ok&&upload(5100,100,false);
  surface->setUploadHints(false,false);
  ok = ok&&cpuView()&&gpuView();
  if(!ok)printf("pending update readback failed\n");

  for(int step=0;ok&&step<1500;++step){
    if(next()%3)bind(next()%2);
    const uint32_t kind=next()%16;
    const uint32_t count=1+next()%(kind==0?bytes-1:kind<4?20000:400),at=next()%(bytes-count);
    for(uint32_t i=0;i<count;++i)want[at+i]=uint8_t(next());
    if(kind==5)want[(at+bytes/2)%bytes]^=1; // a second, distant edit
    surface->setUploadHints(false,drawn.empty()&&next()%4==0); // no pending reader, as promised
    ok &= upload(at,count,kind==5||next()%3==0);
    surface->setUploadHints(false,false);
    if(next()%8==0)ok &= d->backend->submitCommandBuffer()==SVGA3_VLKN_SUCCESS;
    if(next()%4==0)ok &= cpuView();
    if(next()%4==0){
      const uint32_t first=next()%(bytes/2-1),n=1+next()%(bytes/2-first);
      Bounds bounds{};uint32_t low=UINT32_MAX,high=0;
      for(uint32_t i=0;i<n;++i){uint16_t v;memcpy(&v,&want[(first+i)*2],2);low=std::min<uint32_t>(low,v);high=std::max<uint32_t>(high,v);}
      ok &= surface->indexBounds(first*2,n,2,false,bounds)==SVGA3_VLKN_SUCCESS&&bounds.minimum==low&&bounds.maximum==high;
    }
    if(next()%8==0)ok &= drawView();
    if(next()%32==0)ok &= gpuView();
    if(!ok)printf("pending updates diverged at step %d (kind %u, %u+%u)\n",step,kind,at,count);
  }
  ok = ok&&drawView()&&d->backend->waitIdle()==SVGA3_VLKN_SUCCESS&&cpuView()&&
       !memcmp(surface->bufferMapped(),want.data(),bytes);
  d->surfaceMgr->clear();
  ok &= d->backend->waitIdle()==SVGA3_VLKN_SUCCESS&&!d->backend->resourceBudgets().surfaceBytes();
  d->backend->shutdown();
  ok &= !d->backend->validationErrors()&&!d->backend->validationWarnings();
  svga3_vlkn_device_destroy(d);
  printf("pending buffer updates, %zu-byte staging: %s\n",stagingBytes,ok?"PASS":"FAIL");
  return ok;
}
int main() {
  if (!interleaved_update_regression()) return 1;
  if (!pending_update_regression(4096, 192 << 10) || !pending_update_regression(4096, 768 << 10) ||
      !pending_update_regression(4 << 20, 768 << 10)) return 1;
  if (!index_bounds_regression(2) || !index_bounds_regression(4)) return 1;
  if (!gamma_and_relative_regression()) return 1;
  if (!constant_epoch_regression()) return 1;
  Svga3VlknConfig cfg{};
  cfg.apiVersion = VK_API_VERSION_1_1;
  cfg.enableValidationLayers = true;
  auto *d = svga3_vlkn_device_create(&cfg);
  if (!d)
    return 1;
  svga3_vlkn_context_create(d, 1);
  SVGA3dSize rt{64, 64, 1};
  svga3_vlkn_surface_define(d, 1, SVGA3D_SURFACE_HINT_RENDERTARGET,
                            SVGA3D_A8R8G8B8, &rt, 1);
  svga3_vlkn_context_set_render_target(d, 1, SVGA3D_RT_COLOR0, 1, 0, 0);
  SVGA3dRect vp{0, 0, 64, 64};
  svga3_vlkn_context_set_viewport(d, 1, &vp);
  svga3_vlkn_context_set_render_state(d, 1, SVGA3D_RS_CULLMODE,
                                      SVGA3D_FACE_NONE);
  const uint32_t vs[] = {0xfffe0300,    31 | (2 << 24), 0x80000000, DST(1, 0),
                         1 | (2 << 24), DST(4, 0),      SRC(1, 0),  0xffff};
  const uint32_t ps[] = {0xffff0300, 1 | (2 << 24), DST(8, 0), SRC(2, 0),
                         0xffff};
  printf("shader statuses=%d/%d\n",
         svga3_vlkn_context_define_shader(d, 1, 1, SVGA3D_SHADERTYPE_VS, vs,
                                          sizeof(vs) / 4),
         svga3_vlkn_context_define_shader(d, 1, 1, SVGA3D_SHADERTYPE_PS, ps,
                                          sizeof(ps) / 4));
  svga3_vlkn_context_set_shader(d, 1, SVGA3D_SHADERTYPE_VS, 1);
  svga3_vlkn_context_set_shader(d, 1, SVGA3D_SHADERTYPE_PS, 1);
  float red[4] = {1, 0, 0, 1};
  svga3_vlkn_context_set_shader_const(d, 1, 0, SVGA3D_SHADERTYPE_PS,
                                      SVGA3D_CONST_TYPE_FLOAT,
                                      reinterpret_cast<uint32_t *>(red));
  float verts[3][4] = {{-1, -1, .5, 1}, {0, -1, .5, 1}, {-1, 1, .5, 1}};
  SVGA3dSize vb{sizeof(verts), 1, 1};
  svga3_vlkn_surface_define(d, 2, SVGA3D_SURFACE_HINT_VERTEXBUFFER,
                            SVGA3D_BUFFER, &vb, 1);
  SVGA3dBox box{0, 0, 0, sizeof(verts), 1, 1};
  svga3_vlkn_surface_dma_upload(d, 2, 0, &box, verts, sizeof(verts));
  svga3_vlkn_context_clear(d, 1, SVGA3D_CLEAR_COLOR, 0xff000000, 1, 0, nullptr,
                           0);
  SVGA3dVertexDecl decl{};
  decl.identity.type = SVGA3D_DECLTYPE_FLOAT4;
  decl.identity.usage = SVGA3D_DECLUSAGE_POSITION;
  decl.array.surfaceId = 2;
  decl.array.stride = 16;
  SVGA3dPrimitiveRange r{};
  r.primType = SVGA3D_PRIMITIVE_TRIANGLELIST;
  r.primitiveCount = 1;
  r.indexArray.surfaceId = SVGA3D_INVALID_ID;
  printf("draw status=%d\n",
         svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST, &decl, 1,
                                 &r, 1));
  // Repeating byte-identical shader definitions must preserve queued draws.
  // The existing readback below verifies those draws still use the old vertices.
  d->backend->enablePerformanceCounters(true);
  d->backend->resetPerformanceCounters();
  const auto queuedSerial = d->backend->recordingSerial();
  const auto completedSerial = d->backend->completedSubmissionSerial();
  if (svga3_vlkn_context_define_shader(d, 1, 1, SVGA3D_SHADERTYPE_VS, vs, sizeof(vs)/4) != SVGA3_VLKN_SUCCESS ||
      svga3_vlkn_context_define_shader(d, 1, 1, SVGA3D_SHADERTYPE_PS, ps, sizeof(ps)/4) != SVGA3_VLKN_SUCCESS ||
      d->backend->recordingSerial() != queuedSerial ||
      d->backend->completedSubmissionSerial() != completedSerial ||
      d->backend->performanceCounters()->identicalShaderDefinitions != 2 ||
      d->backend->performanceCounters()->queueSubmissions != 0) return 1;
  d->backend->enablePerformanceCounters(false);
  printf("identical shader definitions preserve queued draw: PASS\n");
  for (auto &v : verts)
    v[0] += 1;
  svga3_vlkn_surface_dma_upload(d, 2, 0, &box, verts, sizeof(verts));
  std::vector<uint32_t> pixels(64 * 64);
  svga3_vlkn_surface_dma_download(d, 1, 0, nullptr, pixels.data(), 64 * 4);
  unsigned left = 0, right = 0;
  for (int y = 0; y < 64; y++)
    for (int x = 0; x < 64; x++)
      if (pixels[y * 64 + x] & 0x00ff0000)
        (x < 32 ? left : right)++;
  printf("red pixels left=%u right=%u (expected left>0 right=0)\n", left,
         right);
  bool correct = left > 0 && right == 0;
  SVGA3dSize compressedSize{4, 4, 1};
  correct &=
      svga3_vlkn_surface_define(d, 3, SVGA3D_SURFACE_HINT_TEXTURE, SVGA3D_DXT1,
                                &compressedSize, 1) == SVGA3_VLKN_SUCCESS;
  const uint8_t block[8] = {0, 0xf8, 0xe0, 7, 0x55, 0xaa, 0x33, 0xcc};
  uint8_t output[8] = {};
  correct &= svga3_vlkn_surface_dma_upload(d, 3, 0, nullptr, block, 8) ==
             SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_surface_dma_download(d, 3, 0, nullptr, output, 8) ==
             SVGA3_VLKN_SUCCESS;
  correct &= memcmp(block, output, sizeof(block)) == 0;
  correct &= svga3_vlkn_surface_define(d, 4, SVGA3D_SURFACE_HINT_RENDERTARGET,
                                       SVGA3D_DXT1, &compressedSize, 1) ==
             SVGA3_VLKN_ERROR_UNSUPPORTED_FORMAT;
  printf("compressed texture block roundtrip and attachment rejection: %s\n",
         correct ? "PASS" : "FAIL");
  // The guest adapter must use block rows as well as the direct DMA API.
  // Keep this after the buffer-overwrite assertion: context construction
  // flushes, so inserting it before that assertion would mask its regression.
  correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST,
                                      &decl, 1, &r, 1) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_create(d, 99) == SVGA3_VLKN_SUCCESS;
  correct &= d->backend->validationErrors() == 0;
  correct &= svga3_vlkn_context_destroy(d, 99) == SVGA3_VLKN_SUCCESS;
  printf("context initialization after queued draw: %s\n", correct ? "PASS" : "FAIL");
  SVGA3dSize bcSize{8, 8, 1};
  correct &=
      svga3_vlkn_surface_define(d, 20, SVGA3D_SURFACE_HINT_TEXTURE, SVGA3D_DXT1,
                                &bcSize, 1) == SVGA3_VLKN_SUCCESS;
  correct &=
      svga3_vlkn_surface_define(d, 21, SVGA3D_SURFACE_HINT_TEXTURE, SVGA3D_DXT1,
                                &compressedSize, 1) == SVGA3_VLKN_SUCCESS;
  uint8_t blocks[32], bcRead[32]{};
  for (unsigned i = 0; i < 32; ++i)
    blocks[i] = uint8_t(i + 1);
  SVGA3dGuestImage guest{};
  guest.pitch = 16;
  SVGA3dSurfaceImageId image{20, 0, 0};
  SVGA3dCopyBox bcBox{};
  bcBox.w = 8;
  bcBox.h = 8;
  bcBox.d = 1;
  // FIFO DMA must end a recorded draw before transfer commands.
  correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST,
                                      &decl, 1, &r, 1) == SVGA3_VLKN_SUCCESS;
  correct &= d->surfaceMgr->surfaceDMA(guest, image, SVGA3D_WRITE_HOST_VRAM,
                                       &bcBox, 1, nullptr, blocks,
                                       sizeof(blocks)) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST,
                                      &decl, 1, &r, 1) == SVGA3_VLKN_SUCCESS;
  correct &= d->surfaceMgr->surfaceDMA(guest, image, SVGA3D_READ_HOST_VRAM,
                                       &bcBox, 1, nullptr, bcRead,
                                       sizeof(bcRead)) == SVGA3_VLKN_SUCCESS;
  correct &= memcmp(blocks, bcRead, 32) == 0;
  correct &= d->surfaceMgr->surfaceDMA(guest, image, SVGA3D_WRITE_HOST_VRAM,
                                       &bcBox, 1, nullptr, blocks,
                                       31) == SVGA3_VLKN_ERROR_INVALID_PARAM;
  image.sid = 21;
  bcBox.w = 4;
  bcBox.h = 4;
  bcBox.srcx = 4;
  bcBox.srcy = 4;
  correct &=
      d->surfaceMgr->surfaceDMA(guest, image, SVGA3D_WRITE_HOST_VRAM, &bcBox, 1,
                                nullptr, blocks, 32) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_surface_dma_download(d, 21, 0, nullptr, bcRead, 8) ==
             SVGA3_VLKN_SUCCESS;
  correct &= memcmp(blocks + 24, bcRead, 8) == 0;
  std::vector<uint8_t> guestPage(4096, 0xcd);
  memcpy(guestPage.data(), blocks, 32);
  correct &= d->guestMem->setFramebuffer(guestPage.data(), 0, guestPage.size(),
                                         8, 8, 32, 4) == SVGA3_VLKN_SUCCESS;
  guest.ptr.gmrId = SVGA_GMR_FRAMEBUFFER;
  correct &=
      d->surfaceMgr->surfaceDMA(guest, image, SVGA3D_WRITE_HOST_VRAM, &bcBox, 1,
                                d->guestMem.get()) == SVGA3_VLKN_SUCCESS;
  memset(guestPage.data(), 0xcd, guestPage.size());
  correct &=
      d->surfaceMgr->surfaceDMA(guest, image, SVGA3D_READ_HOST_VRAM, &bcBox, 1,
                                d->guestMem.get()) == SVGA3_VLKN_SUCCESS;
  correct &= memcmp(guestPage.data() + 24, blocks + 24, 8) == 0 &&
             guestPage[23] == 0xcd && guestPage[32] == 0xcd;
  printf("compressed guest/FIFO adapter and exact buffer bounds: %s\n",
         correct ? "PASS" : "FAIL");
  SVGA3dSize depthSize{64, 64, 1};
  correct &= svga3_vlkn_surface_define(d, 5, 0, SVGA3D_Z_D16, &depthSize, 1) ==
             SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_render_target(d, 1, SVGA3D_RT_DEPTH, 5, 0,
                                                  0) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_clear(d, 1, SVGA3D_CLEAR_DEPTH, 0, 0.25f, 0,
                                      nullptr, 0) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_render_target(d, 1, SVGA3D_RT_DEPTH,
                                                  SVGA3D_INVALID_ID, 0,
                                                  0) == SVGA3_VLKN_SUCCESS;
  const uint32_t depthPS[] = {0xffff0300, 31 | (2 << 24), 0x90000000,
                              DST(10, 0), 66 | (3 << 24), DST(0, 0),
                              SRC(2, 1),  SRC(10, 0),     1 | (2 << 24),
                              DST(8, 0),  SRC(0, 0),      0xffff};
  correct &= svga3_vlkn_context_define_shader(d, 1, 2, SVGA3D_SHADERTYPE_PS,
                                              depthPS, sizeof(depthPS) / 4) ==
             SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_shader(d, 1, SVGA3D_SHADERTYPE_PS, 2) ==
             SVGA3_VLKN_SUCCESS;
  const float uv[4] = {0.5f, 0.5f, 0, 0};
  correct &= svga3_vlkn_context_set_shader_const(
                 d, 1, 1, SVGA3D_SHADERTYPE_PS, SVGA3D_CONST_TYPE_FLOAT,
                 reinterpret_cast<const uint32_t *>(uv)) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_texture(d, 1, 0, 5) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_clear(d, 1, SVGA3D_CLEAR_COLOR, 0xff000000, 1,
                                      0, nullptr, 0) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST, &decl,
                                     1, &r, 1) == SVGA3_VLKN_SUCCESS;
  /* Changing sampler state must preserve descriptors for earlier draws and
   * reuse identical states rather than exhausting the global pool. */
  for (unsigned i = 0; i < 320; ++i) {
    correct &= svga3_vlkn_context_set_texture_stage_state(
                   d, 1, 0, SVGA3D_TS_MINFILTER,
                   i % 2 ? SVGA3D_TEX_FILTER_LINEAR
                         : SVGA3D_TEX_FILTER_NEAREST) == SVGA3_VLKN_SUCCESS;
    correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST,
                                       &decl, 1, &r, 1) == SVGA3_VLKN_SUCCESS;
  }
  correct &= svga3_vlkn_surface_dma_download(d, 1, 0, nullptr, pixels.data(),
                                             64 * 4) == SVGA3_VLKN_SUCCESS;
  unsigned grayCount = 0;
  for (auto p : pixels)
    if ((p & 0xffffff) == 0x404040)
      ++grayCount;
  correct &= grayCount > 0;
  const uint32_t depthPixel = pixels[48 * 64 + 40];
  correct &= (depthPixel & 0x00ffffff) == 0x00404040;
  printf("depth texture sample pixel=0x%08x expected=0xff404040\n", depthPixel);
  // Stock Mesa samples DF24 and D24S8_INT as raw depth; the legacy packed
  // 24-bit formats must stay valid too. Vulkan makes these formats optional,
  // so test each one the device advertises as a sampleable depth format.
  const std::pair<SVGA3dSurfaceFormat, uint32_t> depthFormats[] = {
      {SVGA3D_Z_DF24, SVGA3D_DEVCAP_SURFACEFMT_Z_DF24},
      {SVGA3D_Z_D24S8_INT, SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8_INT},
      {SVGA3D_Z_D24X8, SVGA3D_DEVCAP_SURFACEFMT_Z_D24X8},
      {SVGA3D_Z_D24S8, SVGA3D_DEVCAP_SURFACEFMT_Z_D24S8}};
  for (const auto &[format, capId] : depthFormats) {
    uint32_t cap = 0;
    const uint32_t needed = SVGA3DFORMAT_OP_ZSTENCIL | SVGA3DFORMAT_OP_TEXTURE;
    if (!svga3_vlkn_query_cap(d, capId, &cap) || (cap & needed) != needed) {
      printf("packed depth format=%u not advertised; skipped\n", unsigned(format));
      continue;
    }
    correct &= svga3_vlkn_surface_define(d, 5, 0, format, &depthSize, 1) ==
               SVGA3_VLKN_SUCCESS;
    correct &= svga3_vlkn_context_set_render_target(d, 1, SVGA3D_RT_DEPTH,
                                                    5, 0, 0) == SVGA3_VLKN_SUCCESS;
    correct &= svga3_vlkn_context_clear(d, 1, SVGA3D_CLEAR_DEPTH, 0, 0.25f,
                                        0, nullptr, 0) == SVGA3_VLKN_SUCCESS;
    correct &= svga3_vlkn_context_set_render_target(d, 1, SVGA3D_RT_DEPTH,
                                                    SVGA3D_INVALID_ID, 0, 0) ==
               SVGA3_VLKN_SUCCESS;
    correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST,
                                       &decl, 1, &r, 1) == SVGA3_VLKN_SUCCESS;
    correct &= svga3_vlkn_surface_dma_download(d, 1, 0, nullptr, pixels.data(),
                                               64 * 4) == SVGA3_VLKN_SUCCESS;
    correct &= (pixels[48 * 64 + 40] & 0xffffff) == 0x404040;
    printf("packed depth format=%u sample pixel=0x%08x expected=0xff404040\n",
           unsigned(format), pixels[48 * 64 + 40]);
  }
  /* Retire a cache with more than 64 distinct sampler states safely. */
  for (unsigned i = 0; i < 80; ++i) {
    float bias = float(i) / 16;
    uint32_t bits;
    memcpy(&bits, &bias, 4);
    correct &=
        svga3_vlkn_context_set_texture_stage_state(
            d, 1, 0, SVGA3D_TS_TEXTURE_LOD_BIAS, bits) == SVGA3_VLKN_SUCCESS;
    correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST,
                                       &decl, 1, &r, 1) == SVGA3_VLKN_SUCCESS;
  }
  /* A single tracked layout must stay valid across base and non-base mip
   * transfers, GPU copies, scaled blits and mip generation. */
  const SVGA3dSize levels[] = {{8, 8, 1}, {4, 4, 1}, {2, 2, 1}, {1, 1, 1}};
  correct &= svga3_vlkn_surface_define(d, 6, SVGA3D_SURFACE_HINT_TEXTURE,
                                       SVGA3D_A8R8G8B8, levels,
                                       4) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_surface_define(d, 7, SVGA3D_SURFACE_HINT_TEXTURE,
                                       SVGA3D_A8R8G8B8, levels,
                                       4) == SVGA3_VLKN_SUCCESS;
  std::vector<uint32_t> solid(64, 0xff123456), small(16, 0xffabcdef), read(64);
  correct &= svga3_vlkn_surface_dma_upload(d, 6, 0, nullptr, solid.data(),
                                           32) == SVGA3_VLKN_SUCCESS;
  // Widening the sampled mip view must preserve the view referenced by an
  // earlier queued draw and its cached descriptor set.
  correct &= svga3_vlkn_context_set_texture(d, 1, 0, 6) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_texture_stage_state(
                 d, 1, 0, SVGA3D_TS_MIPFILTER, SVGA3D_TEX_FILTER_NONE) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST,
                                     &decl, 1, &r, 1) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_texture_stage_state(
                 d, 1, 0, SVGA3D_TS_MIPFILTER, SVGA3D_TEX_FILTER_NEAREST) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST,
                                     &decl, 1, &r, 1) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_device_wait_idle(d) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_surface_dma_download(d, 1, 0, nullptr, pixels.data(),
                                             64 * 4) == SVGA3_VLKN_SUCCESS;
  correct &= pixels[48 * 64 + 40] == solid[0];
  correct &= d->backend->validationErrors() == 0 && d->backend->validationWarnings() == 0;
  printf("sampled mip view survives queued draws: %s\n", correct ? "PASS" : "FAIL");
  correct &= svga3_vlkn_surface_dma_upload(d, 6, 1, nullptr, small.data(),
                                           16) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_surface_dma_download(d, 6, 0, nullptr, read.data(),
                                             32) == SVGA3_VLKN_SUCCESS;
  correct &= read == solid;
  SVGA3dCopyBox region{};
  region.w = 8;
  region.h = 8;
  region.d = 1;
  correct &= svga3_vlkn_surface_copy(d, 6, 7, &region, 1) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_surface_dma_download(d, 7, 0, nullptr, read.data(),
                                             32) == SVGA3_VLKN_SUCCESS;
  correct &= read == solid;
  SVGA3dBox full{0, 0, 0, 8, 8, 1};
  correct &= svga3_vlkn_surface_stretch_blt(d, 6, 7, &full, &full,
                                            SVGA3D_STRETCH_BLT_LINEAR) ==
             SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_surface_generate_mipmaps(
                 d, 7, SVGA3D_TEX_FILTER_LINEAR) == SVGA3_VLKN_SUCCESS;
  std::vector<uint32_t> generated(16);
  correct &= svga3_vlkn_surface_dma_download(d, 7, 1, nullptr, generated.data(),
                                             16) == SVGA3_VLKN_SUCCESS;
  correct &= generated == std::vector<uint32_t>(16, solid[0]);
  printf("sampler retirement and image transfer regressions: %s\n",
         correct ? "PASS" : "FAIL");
  /* Allocating constants before a framebuffer-change flush used to let
   * the next draw reuse the first draw's slot before it was submitted. */
  correct &= svga3_vlkn_device_wait_idle(d) == SVGA3_VLKN_SUCCESS;
  correct &=
      svga3_vlkn_surface_define(d, 8, SVGA3D_SURFACE_HINT_RENDERTARGET,
                                SVGA3D_A8R8G8B8, &rt, 1) == SVGA3_VLKN_SUCCESS;
  const float pair[6][4] = {{-1, -1, .5, 1}, {0, -1, .5, 1}, {-1, 1, .5, 1},
                            {0, -1, .5, 1},  {1, -1, .5, 1}, {0, 1, .5, 1}};
  SVGA3dSize pairSize{sizeof(pair), 1, 1};
  correct &= svga3_vlkn_surface_define(d, 9, SVGA3D_SURFACE_HINT_VERTEXBUFFER,
                                       SVGA3D_BUFFER, &pairSize,
                                       1) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_surface_dma_upload(d, 9, 0, nullptr, pair,
                                           sizeof(pair)) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_shader(d, 1, SVGA3D_SHADERTYPE_PS, 1) ==
             SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_texture(d, 1, 0, SVGA3D_INVALID_ID) ==
             SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_render_target(d, 1, SVGA3D_RT_COLOR0, 1, 0,
                                                  0) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_clear(d, 1, SVGA3D_CLEAR_COLOR, 0xff000000, 1,
                                      0, nullptr, 0) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_render_target(d, 1, SVGA3D_RT_COLOR0, 8, 0,
                                                  0) == SVGA3_VLKN_SUCCESS;
  decl.array.surfaceId = 9;
  r.indexBias = 0;
  correct &= svga3_vlkn_context_set_shader_const(
                 d, 1, 0, SVGA3D_SHADERTYPE_PS, SVGA3D_CONST_TYPE_FLOAT,
                 reinterpret_cast<uint32_t *>(red)) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST, &decl,
                                     1, &r, 1) == SVGA3_VLKN_SUCCESS;
  const float blue[4] = {0, 0, 1, 1};
  r.indexBias = 3;
  correct &=
      svga3_vlkn_context_set_shader_const(
          d, 1, 0, SVGA3D_SHADERTYPE_PS, SVGA3D_CONST_TYPE_FLOAT,
          reinterpret_cast<const uint32_t *>(blue)) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST, &decl,
                                     1, &r, 1) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_surface_dma_download(d, 8, 0, nullptr, pixels.data(),
                                             256) == SVGA3_VLKN_SUCCESS;
  correct &= (pixels[48 * 64 + 8] & 0xffffff) == 0xff0000 &&
             (pixels[48 * 64 + 40] & 0xffffff) == 0x0000ff;
  printf("constants across framebuffer submission: %s (%08x/%08x)\n",
         correct ? "PASS" : "FAIL", pixels[48 * 64 + 8], pixels[48 * 64 + 40]);
  const uint32_t comparePS[] = {0xffff0300, 12 | (3 << 24), DST(8, 0),
                                SRC(2, 0),  SRC(2, 1),      0xffff};
  correct &= svga3_vlkn_context_define_shader(
                 d, 1, 3, SVGA3D_SHADERTYPE_PS, comparePS,
                 sizeof(comparePS) / 4) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_shader(d, 1, SVGA3D_SHADERTYPE_PS, 3) ==
             SVGA3_VLKN_SUCCESS;
  const float lessA[4] = {0.2f, 0.5f, 0.8f, 1},
              lessB[4] = {0.1f, 0.6f, 0.8f, 2};
  correct &=
      svga3_vlkn_context_set_shader_const(
          d, 1, 0, SVGA3D_SHADERTYPE_PS, SVGA3D_CONST_TYPE_FLOAT,
          reinterpret_cast<const uint32_t *>(lessA)) == SVGA3_VLKN_SUCCESS;
  correct &=
      svga3_vlkn_context_set_shader_const(
          d, 1, 1, SVGA3D_SHADERTYPE_PS, SVGA3D_CONST_TYPE_FLOAT,
          reinterpret_cast<const uint32_t *>(lessB)) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST, &decl,
                                     1, &r, 1) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_surface_dma_download(d, 8, 0, nullptr, pixels.data(),
                                             256) == SVGA3_VLKN_SUCCESS;
  correct &= pixels[48 * 64 + 40] == 0xff00ff00;
  printf("SLT less/equal/greater comparisons: %s\n", correct ? "PASS" : "FAIL");
  const uint32_t discardPS[] = {
      0xffff0300, 1 | (2 << 24), DST(0, 0), SRC(2, 0), 65 | (1 << 24),
      DST(0, 0),  1 | (2 << 24), DST(8, 0), SRC(2, 1), 0xffff};
  correct &= svga3_vlkn_context_define_shader(
                 d, 1, 4, SVGA3D_SHADERTYPE_PS, discardPS,
                 sizeof(discardPS) / 4) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_shader(d, 1, SVGA3D_SHADERTYPE_PS, 4) ==
             SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_clear(d, 1, SVGA3D_CLEAR_COLOR, 0xff0000ff, 1,
                                      0, nullptr, 0) == SVGA3_VLKN_SUCCESS;
  const float negativeZ[4] = {0, 0, -1, 1}, positive[4] = {0, 0, 0, 1};
  correct &=
      svga3_vlkn_context_set_shader_const(
          d, 1, 0, SVGA3D_SHADERTYPE_PS, SVGA3D_CONST_TYPE_FLOAT,
          reinterpret_cast<const uint32_t *>(negativeZ)) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_set_shader_const(
                 d, 1, 1, SVGA3D_SHADERTYPE_PS, SVGA3D_CONST_TYPE_FLOAT,
                 reinterpret_cast<const uint32_t *>(red)) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST, &decl,
                                     1, &r, 1) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_surface_dma_download(d, 8, 0, nullptr, pixels.data(),
                                             256) == SVGA3_VLKN_SUCCESS;
  correct &= pixels[48 * 64 + 40] == 0xff0000ff;
  correct &=
      svga3_vlkn_context_set_shader_const(
          d, 1, 0, SVGA3D_SHADERTYPE_PS, SVGA3D_CONST_TYPE_FLOAT,
          reinterpret_cast<const uint32_t *>(positive)) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST, &decl,
                                     1, &r, 1) == SVGA3_VLKN_SUCCESS;
  correct &= svga3_vlkn_surface_dma_download(d, 8, 0, nullptr, pixels.data(),
                                             256) == SVGA3_VLKN_SUCCESS;
  correct &= pixels[48 * 64 + 40] == 0xffff0000;
  printf("TEXKILL negative and nonnegative pixel tests: %s\n",
         correct ? "PASS" : "FAIL");
  for (unsigned negate = 0; negate < 2; ++negate) {
    const uint32_t outputPredPS[] = {0xffff0300,
                                     1 | (2 << 24),
                                     DST(8, 0),
                                     SRC(2, 2),
                                     94 | (3 << 24) | (4 << 16),
                                     DST(19, 0),
                                     SRC(2, 0),
                                     SRC(2, 1),
                                     1 | (3 << 24) | (1u << 28),
                                     DST(8, 0),
                                     SRC(19, 0) | (negate ? (1u << 13) : 0),
                                     SRC(2, 3),
                                     0xffff};
    correct &= svga3_vlkn_context_define_shader(
                   d, 1, 5, SVGA3D_SHADERTYPE_PS, outputPredPS,
                   sizeof(outputPredPS) / 4) == SVGA3_VLKN_SUCCESS;
    correct &= svga3_vlkn_context_set_shader(d, 1, SVGA3D_SHADERTYPE_PS, 5) ==
               SVGA3_VLKN_SUCCESS;
    for (unsigned ci = 0; ci < 4; ++ci) {
      const float *c = ci == 0 ? lessA : ci == 1 ? lessB : ci == 2 ? blue : red;
      correct &=
          svga3_vlkn_context_set_shader_const(
              d, 1, ci, SVGA3D_SHADERTYPE_PS, SVGA3D_CONST_TYPE_FLOAT,
              reinterpret_cast<const uint32_t *>(c)) == SVGA3_VLKN_SUCCESS;
    }
    correct &= svga3_vlkn_context_draw(d, 1, SVGA3D_PRIMITIVE_TRIANGLELIST,
                                       &decl, 1, &r, 1) == SVGA3_VLKN_SUCCESS;
    correct &= svga3_vlkn_surface_dma_download(d, 8, 0, nullptr, pixels.data(),
                                               256) == SVGA3_VLKN_SUCCESS;
    correct &= pixels[48 * 64 + 40] == (negate ? 0xffff0000 : 0xff0000ff);
  }
  printf("predicated output and negated predicate pixels: %s\n",
         correct ? "PASS" : "FAIL");
  d->contextMgr->clear();
  d->surfaceMgr->clear();
  correct &= d->backend->waitIdle() == SVGA3_VLKN_SUCCESS;
  d->backend->shutdown();
  correct &= d->backend->validationErrors() == 0 &&
             d->backend->validationWarnings() == 0;
  svga3_vlkn_device_destroy(d);
  correct &= batched_image_transfer_regression();
  correct &= staging_wrap_regression();
  correct &= robust_index_regression();
  return correct ? 0 : 1;
}
