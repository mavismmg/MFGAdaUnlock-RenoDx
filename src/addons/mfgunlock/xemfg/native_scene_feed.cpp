// SPDX-License-Identifier: MIT
#include "native_scene_feed.hpp"
#include "native_constants.hpp"
#include "native_frame_packet.hpp"
#include "native_synthetic.hpp"
#include <DirectXMath.h>

namespace mfgunlock::xemfg::native::scene {
namespace {
std::atomic<uint32_t> logBudget{};
packet::Resource Input(xefg_swapchain_resource_type_t type,ID3D12Resource* resource,uint32_t state,
    ID3D12GraphicsCommandList* list,const DejitterRegion& extent) {
  packet::Resource input;
  input.type=type; input.native=resource; input.headerValid=resource!=nullptr; input.state=state;
  input.lifecycle=packet::Lifecycle::OnlyNow; input.rawLifecycle=uint32_t(input.lifecycle);
  input.producer=list; input.extent=extent;
  return input;
}
}
bool Tag(ID3D12GraphicsCommandList* list,const scenefeed::XemfgFrame& f,uint64_t& submission) noexcept try {
  submission=0;
  if(!list || !f.depth || !f.motion || !f.width || !f.height || !f.motion_width || !f.motion_height) return false;
  const auto o=Active();
  if(!o) return false;
  // A game with DLSS keeps its adapter: its FSR or XeSS call stands in for the DLSS evaluation.
  const char* const adapter=synthetic::Owner()==synthetic::kDlssSr?synthetic::kDlssSr:synthetic::kSceneFeed;
  const auto id=synthetic::SubmitFrame(o,adapter);
  if(!id) return false;
  auto& s=State();
  if(!s.requested.load()) { s.requested=true; s.nativeOff=true; s.reflexOptionsReady=true; s.reflexOff=true; }
  xefg_swapchain_frame_constant_data_t data{};
  packet::Conventions stated;
  stated.depthInverted=f.reversed; stated.motionJittered=f.jittered_motion;
  uint32_t issues{};
  if(f.reversed!=o->invert) issues|=ConstantDepth;
  if(f.jittered_motion!=o->jitter) issues|=ConstantJitterMode;
  // The view is the identity (the camera's motion is in the vectors); the field of view is the game's when it is known.
  constexpr float kNear=.1f,kFar=10000.f;
  const float fov=f.vertical_fov>.1f && f.vertical_fov<3.f?f.vertical_fov:1.0471976f;
  DirectX::XMFLOAT4X4 projection;
  DirectX::XMStoreFloat4x4(&projection,DirectX::XMMatrixPerspectiveFovLH(fov,float(f.width)/float(f.height),
      f.reversed?kFar:kNear,f.reversed?kNear:kFar));
  memcpy(data.projectionMatrix,&projection,sizeof(data.projectionMatrix));
  for(unsigned i=0;i<16;++i) data.viewMatrix[i]=i%5==0?1.f:0.f;
  data.jitterOffsetX=f.jitter_x; data.jitterOffsetY=f.jitter_y;
  data.motionVectorScaleX=f.scale_x/float(f.motion_width);
  data.motionVectorScaleY=f.scale_y/float(f.motion_height);
  data.resetHistory=f.reset;
  if(!ConstantFinite(data.jitterOffsetX) || !ConstantFinite(data.jitterOffsetY)) issues|=ConstantJitter;
  if(!ConstantFinite(data.motionVectorScaleX) || !ConstantFinite(data.motionVectorScaleY)) issues|=ConstantMotionScale;
  packet::Conventions learn;
  {
    std::lock_guard io(o->io);
    if(auto* frame=FindFrame(*o,id)) {
      frame->viewport=0;
      packet::SubmitResource(*o,*frame,id,Input(XEFG_SWAPCHAIN_RES_DEPTH,f.depth,f.depth_state,list,{f.depth_x,f.depth_y,f.width,f.height}));
      packet::SubmitResource(*o,*frame,id,Input(XEFG_SWAPCHAIN_RES_MOTION_VECTOR,f.motion,f.motion_state,list,
          {f.motion_x,f.motion_y,f.motion_width,f.motion_height}));
      learn=packet::SubmitConstants(*frame,issues,data,stated);
      if(const auto line=logBudget.load(); line<4 || (issues && line<12)) {
        ++logBudget;
        xess_mod::WriteLog("native_scene_frame","\"id\":"+std::to_string(id)+",\"adapter\":\""+adapter+"\",\"issues\":"+std::to_string(issues)
            +",\"resources\":"+std::to_string(frame->resources)+",\"width\":"+std::to_string(f.width)+",\"height\":"+std::to_string(f.height)
            +",\"reversed\":"+(f.reversed?"true":"false")+",\"reset\":"+(f.reset?"true":"false"));
      }
    }
  }
  if(learn.depthInverted || learn.motionJittered) LearnStatedConventions(learn.depthInverted,learn.motionJittered);
  submission=id;
  return true;
} catch(...) { return false; }
int Reversed() noexcept try { const auto o=Active(); return o?int(o->invert):-1; } catch(...) { return -1; }
void Cancel(uint64_t submission) noexcept try {
  const auto o=Active();
  if(!o || !submission) return;
  std::lock_guard io(o->io);
  if(auto* frame=FindFrame(*o,uint32_t(submission))) frame->failed=true;
} catch(...) {}
}
