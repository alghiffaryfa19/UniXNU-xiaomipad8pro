/* SPDX-License-Identifier: MIT */
/* Record the staged 0017 draw path against a small PM4 emitter double. */
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <vector>
#include <vulkan/vulkan_core.h>

enum chip { A6XX = 6, A7XX, A8XX };
enum Debug { NO_FB_FLUSH = 1, FB_FLUSH_ALL = 2, A830_FB_COHERENT = 4, A830_FB_TRACE = 8 };
static unsigned debug_flags;
#define TU_DEBUG_START(flag) (debug_flags & (flag))

enum { MESA_SHADER_FRAGMENT, TU_CMD_DIRTY_FS = 1 };
enum {
   TU_CMD_FLAG_CACHE_INVALIDATE = 1,
   TU_CMD_FLAG_BLIT_CACHE_CLEAN = 2,
   TU_CMD_FLAG_WAIT_FOR_IDLE = 4,
   CLEAR_OR_BARRIER = 8,
};
constexpr bool vk_format_is_color(VkFormat format) { return format == VK_FORMAT_R8G8B8A8_UNORM; }

struct tu_subpass_attachment { uint32_t attachment; };
struct tu_subpass {
   bool raster_order_color_access = true, feedback_loop_color = true;
   bool feedback_loop_ds = false, custom_resolve = false;
   uint32_t multiview_mask = 0, input_count = 2, color_count = 1;
   VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT;
   tu_subpass_attachment *input_attachments, *color_attachments;
   bool ordered_color_feedback = false;
   uint32_t resolve_count = 0;
   tu_subpass_attachment *resolve_attachments = nullptr;
};
struct tu_render_pass_attachment { VkSampleCountFlagBits samples; VkFormat format; };
struct tu_render_pass {
   uint32_t user_attachment_count;
   tu_render_pass_attachment *attachments;
};
struct tu_shader {
   struct { bool dynamic_input_attachments_used = false; } fs;
   struct Variant { uint32_t num_samp; } *variant;
};
struct tu_framebuffer { uint32_t layers = 1; };
struct tu_device { bool darwin_a830_fb_coherent = true; };

struct tu_cmd_buffer {
   struct {
      VkCommandBufferLevel level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
      struct {
         struct { VkSampleCountFlagBits rasterization_samples = VK_SAMPLE_COUNT_1_BIT; } ms;
         VkImageAspectFlags feedback_loops = 0;
      } dynamic_graphics_state;
   } vk;
   tu_render_pass dynamic_pass{};
   struct {
      tu_shader *shaders[1];
      tu_render_pass *pass;
      tu_framebuffer *framebuffer;
      tu_subpass *subpass;
      bool pipeline_raster_order_color_access = true, raster_order_attachment_access = true;
      bool pipeline_disable_gmem = false, blit_cache_cleaned = false;
      VkImageAspectFlags pipeline_feedback_loops = 0;
      unsigned dirty = TU_CMD_DIRTY_FS;
      struct { unsigned flush_bits = CLEAR_OR_BARRIER; } renderpass_cache{};
      struct { unsigned retained = 0, skipped = 0; } fb_drain_pending{};
      struct { bool fb_drain_after_clear = false; } rp{};
   } state;
   tu_device *device;
};

enum Packet {
   CP_COND_REG_EXEC, FD_CCU_CLEAN_COLOR, FD_CCU_CLEAN_DEPTH, FD_CACHE_INVALIDATE,
   FD_CCU_CLEAN_BLIT_CACHE, CP_WAIT_MEM_WRITES, CP_WAIT_FOR_IDLE, CP_WAIT_FOR_ME, END_COND,
};
enum { RENDER_MODE = 1, CP_COND_REG_EXEC_0_SYSMEM = 2 };
constexpr unsigned CP_COND_REG_EXEC_0_MODE(unsigned mode) { return mode; }
enum RenderMode { SYSMEM, GMEM, BINNING };

struct tu_cs {
   RenderMode mode;
   unsigned normal_flushes = 0, flush_bits = 0;
   std::vector<Packet> recorded{}, executed{};
   bool in_sysmem_cond = false;

   void emit(Packet packet)
   {
      assert(normal_flushes == 1);
      recorded.push_back(packet);
      if (in_sysmem_cond && mode == SYSMEM)
         executed.push_back(packet);
   }
};

static thread_local tu_cs *stream;
template <chip CHIP> void tu_emit_cache_flush_renderpass(tu_cmd_buffer *cmd)
{
   stream->normal_flushes++;
   stream->flush_bits = cmd->state.renderpass_cache.flush_bits;
   cmd->state.renderpass_cache.flush_bits = 0;
}
static void mesa_logi(const char *, const char *) {}
static void tu_cond_exec_start(tu_cs *cs, unsigned condition)
{
   assert(condition == (RENDER_MODE | CP_COND_REG_EXEC_0_SYSMEM));
   assert(!cs->in_sysmem_cond);
   cs->emit(CP_COND_REG_EXEC);
   cs->in_sysmem_cond = true;
}
static void tu_cond_exec_end(tu_cs *cs)
{
   assert(cs->in_sysmem_cond);
   cs->in_sysmem_cond = false;
   cs->emit(END_COND);
}
template <chip CHIP> void tu_emit_event_write(tu_cmd_buffer *, tu_cs *cs, Packet event)
{
   assert(cs->in_sysmem_cond);
   cs->emit(event);
}
static void tu_cs_emit_pkt7(tu_cs *cs, Packet opcode, unsigned payload_size)
{
   assert(cs->in_sysmem_cond && !payload_size);
   cs->emit(opcode);
}
static void tu_cs_emit_wfi(tu_cs *cs) { tu_cs_emit_pkt7(cs, CP_WAIT_FOR_IDLE, 0); }

#include "feedback_packets_mesa.h"

struct Fixture {
   tu_subpass_attachment inputs[2]{{0}, {VK_ATTACHMENT_UNUSED}}, color{0};
   tu_subpass_attachment resolve{VK_ATTACHMENT_UNUSED};
   tu_subpass subpass{true, true, false, false, 0, 2, 1, VK_SAMPLE_COUNT_1_BIT, inputs, &color};
   tu_render_pass_attachment attachments[2]{
      {VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_R8G8B8A8_UNORM},
      {VK_SAMPLE_COUNT_1_BIT, VK_FORMAT_R8G8B8A8_UNORM},
   };
   VkAttachmentDescription2 descriptions[2]{};
   tu_render_pass pass{2, attachments};
   tu_framebuffer framebuffer{};
   tu_shader::Variant variant{1};
   tu_shader shader{{}, &variant};
   tu_device device{};
   tu_cmd_buffer cmd{{}, {}, {{&shader}, &pass, &framebuffer, &subpass}, &device};

   void classify()
   {
      subpass.ordered_color_feedback =
         tu_subpass_has_ordered_color_feedback(&pass, &subpass, descriptions);
   }
};

static unsigned checks;
template <typename Change>
void check(unsigned flags, RenderMode mode, unsigned retained, unsigned skipped,
           unsigned sync, Change change)
{
   Fixture fixture;
   change(fixture);
   fixture.classify();
   debug_flags = flags;
   tu_cs cs{mode};
   stream = &cs;
   record_draw<A8XX>(&fixture.cmd, &cs);
   const std::vector<Packet> drain{
      FD_CCU_CLEAN_COLOR, FD_CCU_CLEAN_DEPTH, FD_CACHE_INVALIDATE,
      FD_CCU_CLEAN_BLIT_CACHE, CP_WAIT_MEM_WRITES, CP_WAIT_FOR_IDLE, CP_WAIT_FOR_ME,
   };
   std::vector<Packet> conditional = drain;
   conditional.insert(conditional.begin(), CP_COND_REG_EXEC);
   conditional.push_back(END_COND);
   assert(cs.recorded == (retained ? conditional : std::vector<Packet>{}));
   assert(cs.executed == (retained && mode == SYSMEM ? drain : std::vector<Packet>{}));
   assert(cs.normal_flushes == 1 && cs.flush_bits == sync);
   const auto &counts = fixture.cmd.state.fb_drain_pending;
   assert(counts.retained == ((flags & A830_FB_TRACE) ? retained : 0));
   assert(counts.skipped == ((flags & A830_FB_TRACE) ? skipped : 0));
   ++checks;
}

int main()
{
   constexpr unsigned scoped = A830_FB_COHERENT | A830_FB_TRACE;
   constexpr unsigned ordinary = CLEAR_OR_BARRIER;
   auto unchanged = [](Fixture &) {};
   for (auto mode : {SYSMEM, GMEM, BINNING}) {
      check(0, mode, 1, 0, ordinary, unchanged);
      check(A830_FB_TRACE, mode, 1, 0, ordinary, unchanged);
      check(scoped, mode, 0, 1, ordinary, unchanged);
      check(scoped | FB_FLUSH_ALL, mode, 1, 0, ordinary, unchanged);
      check(scoped | FB_FLUSH_ALL | NO_FB_FLUSH, mode, 0, 1, ordinary, unchanged);
   }
   check(NO_FB_FLUSH, SYSMEM, 0, 1, ordinary, unchanged);

   auto fallback = [&](auto change) { check(scoped, SYSMEM, 1, 0, ordinary, change); };
   fallback([](Fixture &f) { f.device.darwin_a830_fb_coherent = false; });
   fallback([](Fixture &f) { f.subpass.raster_order_color_access = false; });
   fallback([](Fixture &f) { f.cmd.state.pipeline_raster_order_color_access = false; });
   fallback([](Fixture &f) { f.cmd.state.pipeline_disable_gmem = true; });
   fallback([](Fixture &f) { f.cmd.vk.dynamic_graphics_state.feedback_loops = VK_IMAGE_ASPECT_COLOR_BIT; });
   fallback([](Fixture &f) { f.cmd.state.pipeline_feedback_loops = VK_IMAGE_ASPECT_DEPTH_BIT; });
   fallback([](Fixture &f) { f.subpass.feedback_loop_ds = true; });
   fallback([](Fixture &f) { f.subpass.custom_resolve = true; });
   fallback([](Fixture &f) { f.descriptions[0].flags = VK_ATTACHMENT_DESCRIPTION_MAY_ALIAS_BIT; });
   fallback([](Fixture &f) {
      f.resolve.attachment = 1;
      f.subpass.resolve_count = 1;
      f.subpass.resolve_attachments = &f.resolve;
   });
   check(scoped, SYSMEM, 0, 1, ordinary, [](Fixture &f) {
      f.subpass.resolve_count = 1;
      f.subpass.resolve_attachments = &f.resolve;
   });
   fallback([](Fixture &f) { f.subpass.multiview_mask = 1; });
   fallback([](Fixture &f) { f.framebuffer.layers = 2; });
   fallback([](Fixture &f) { f.subpass.samples = VK_SAMPLE_COUNT_4_BIT; });
   fallback([](Fixture &f) { f.cmd.vk.dynamic_graphics_state.ms.rasterization_samples = VK_SAMPLE_COUNT_4_BIT; });
   fallback([](Fixture &f) { f.cmd.vk.level = VK_COMMAND_BUFFER_LEVEL_SECONDARY; });
   fallback([](Fixture &f) { f.cmd.state.framebuffer = nullptr; });
   fallback([](Fixture &f) { f.inputs[0].attachment = VK_ATTACHMENT_UNUSED; });
   fallback([](Fixture &f) { f.inputs[1].attachment = 1; }); // input-only from another subpass
   fallback([](Fixture &f) { f.inputs[1].attachment = 2; }); // out of range
   fallback([](Fixture &f) { f.attachments[0].format = VK_FORMAT_D32_SFLOAT; });
   fallback([](Fixture &f) { f.attachments[0].samples = VK_SAMPLE_COUNT_4_BIT; });

   auto ordinary_sampling = [](Fixture &f) { f.variant.num_samp = 0; };
   check(scoped, SYSMEM, 0, 0, ordinary, ordinary_sampling);
   check(scoped | FB_FLUSH_ALL, SYSMEM, 1, 0, ordinary, ordinary_sampling);
   check(scoped | FB_FLUSH_ALL | NO_FB_FLUSH, SYSMEM, 0, 0, ordinary, ordinary_sampling);
   constexpr unsigned dynamic_sync =
      ordinary | TU_CMD_FLAG_CACHE_INVALIDATE | TU_CMD_FLAG_BLIT_CACHE_CLEAN | TU_CMD_FLAG_WAIT_FOR_IDLE;
   check(scoped, SYSMEM, 1, 0, dynamic_sync, [](Fixture &f) {
      f.cmd.state.pass = &f.cmd.dynamic_pass;
      f.shader.fs.dynamic_input_attachments_used = true;
   });
   check(scoped | NO_FB_FLUSH, SYSMEM, 0, 1, dynamic_sync, [](Fixture &f) {
      f.cmd.state.pass = &f.cmd.dynamic_pass;
      f.shader.fs.dynamic_input_attachments_used = true;
   });

   debug_flags = scoped;
   auto record = [](bool after_clear) {
      Fixture fixture;
      fixture.classify();
      fixture.cmd.state.rp.fb_drain_after_clear = after_clear;
      auto draw = [&] {
         tu_cs cs{SYSMEM};
         stream = &cs;
         record_draw<A8XX>(&fixture.cmd, &cs);
         return !cs.executed.empty();
      };
      assert(draw() == after_clear);
      assert(!fixture.cmd.state.rp.fb_drain_after_clear);
      assert(!draw());
      const auto &counts = fixture.cmd.state.fb_drain_pending;
      assert(counts.retained == unsigned(after_clear));
      assert(counts.skipped == 2 - unsigned(after_clear));
   };
   std::thread cleared(record, true);
   std::thread unchanged_buffer(record, false);
   cleared.join();
   unchanged_buffer.join();
   checks += 2;

   std::printf("PASS feedback-packets: %u cases\n", checks);
}
