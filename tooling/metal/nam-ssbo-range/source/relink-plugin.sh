#!/bin/bash
# Relink NativeAdrenoMetal (frontend 0001..0022) over a new bridge archive:
# an exact replication of build-turnip-a830.sh step 5 (wt-combined175 @ 5673e143),
# with the link going straight to the FINAL output name so the linker-signed
# identifier is clean (the script's $EXE.new staging leaks into the identifier).
set -euo pipefail
S=$(cd "$(dirname "$0")" && pwd)
D=$S/build/c179-frontend-inputs/piano
P=$D/tooling/metal/turnip-a830
U=$S/build/c179-frontend-inputs/AdrenoMetal
O=$S/build
BRIDGE=${BRIDGE:-$S/out/libnative_metal_bridge-c180.a}
EXE=${EXE:-$S/NativeAdrenoMetal}

sha() { shasum -a 256 "$1" | cut -d' ' -f1; }
apply_patch_file() {
  local input=$1; shift
  LC_ALL=C /usr/bin/patch -f -s -F 0 -V never -r /dev/null "$@" < "$input" || {
    echo "patch did not apply: $(basename "$input")" >&2
    return 1
  }
}

FRONTEND_ID=$(python3 -B "$S/tooling/kernel/build-kernel.py" --hash-tree "$U")
FRONTEND_PIN=e3f803822aa5019648530bac297d7f4d3a46bca9a29eff45a796fe18bb69bb9d
[ "$FRONTEND_ID" = "$FRONTEND_PIN" ] || { echo "FRONTEND_DIR digest mismatch" >&2; exit 1; }
BRIDGE_ID=$(sha "$BRIDGE")
echo "bridge $BRIDGE_ID"

export DEVELOPER_DIR=${DEVELOPER_DIR:-/Applications/Xcode.app/Contents/Developer}
SDK=$(xcrun --sdk macosx --show-sdk-path)
mkdir -p "$O/plugin"

CXX=(xcrun clang++ -target arm64e-apple-macos14.0 -isysroot "$SDK" -fobjc-arc -O2 -std=c++17 -Wno-deprecated-declarations -Wno-unguarded-availability-new -c
     -x objective-c++ -I "$U" -I "$P/frontend" "-ffile-prefix-map=$O/plugin=." "-ffile-prefix-map=$P=." "-ffile-prefix-map=$U=.")
CXX+=(-fno-objc-msgsend-selector-stubs)

# plugin.o: repo-owned plugin source + plugin/*.patch in order
PLUGIN_SRC=$P/plugin/NativeAdrenoMetalPlugin.mm
PLUGIN_PATCHES=()
for p in "$P"/plugin/*.patch; do [ -f "$p" ] && PLUGIN_PATCHES+=("$p"); done
if [ ${#PLUGIN_PATCHES[@]} -gt 0 ]; then
  cp "$PLUGIN_SRC" "$O/plugin/plugin.mm.new"
  for p in "${PLUGIN_PATCHES[@]}"; do apply_patch_file "$p" "$O/plugin/plugin.mm.new"; done
  cmp -s "$O/plugin/plugin.mm.new" "$O/plugin/plugin.mm" || cp "$O/plugin/plugin.mm.new" "$O/plugin/plugin.mm"
  rm -f "$O/plugin/plugin.mm.new"
  PLUGIN_SRC=$O/plugin/plugin.mm
fi
"${CXX[@]}" -I "$P" "$PLUGIN_SRC" -o "$O/plugin/plugin.o"
echo "plugin: $P/plugin/NativeAdrenoMetalPlugin.mm + ${#PLUGIN_PATCHES[@]} patch(es)"

# frontend.o: piano-frontend-patch.py + frontend/*.patch (0001..0022) in order
python3 "$P/frontend/piano-frontend-patch.py" "$U/NativeBridgeMetalFrontend.mm" "$O/plugin/frontend.mm.new" 2> "$O/plugin/frontend-patch.log"
FRONTEND_PATCHES=()
for p in "$P"/frontend/*.patch; do [ -f "$p" ] && FRONTEND_PATCHES+=("$p"); done
for p in "${FRONTEND_PATCHES[@]}"; do apply_patch_file "$p" "$O/plugin/frontend.mm.new"; done
cmp -s "$O/plugin/frontend.mm.new" "$O/plugin/frontend.mm" || cp "$O/plugin/frontend.mm.new" "$O/plugin/frontend.mm"
rm -f "$O/plugin/frontend.mm.new"
echo "frontend: $U/NativeBridgeMetalFrontend.mm + piano patch + ${#FRONTEND_PATCHES[@]} patch(es)"
"${CXX[@]}" "$O/plugin/frontend.mm" -o "$O/plugin/frontend.o"

# reporter.o: the abort reporter, always linked when present
if [ -f "$P/abort_reporter.mm" ]; then
  "${CXX[@]}" "$P/abort_reporter.mm" -o "$O/plugin/reporter.o"
  EXTRA_OBJECTS=("$O/plugin/reporter.o")
else
  EXTRA_OBJECTS=()
fi

# The link, over the new archive, to the FINAL output name (linker-signed identifier clean).
rm -f "$EXE"
PRIVATE_BRIDGE_SYMBOLS=()
for helper in device_open_with_legacy_cache event_signal_failed_command sampler_new_with_lod_bias buffer_make_aliasable buffer_is_aliasable texture_make_aliasable texture_is_aliasable \
              dynamic_library_air dynamic_library_serialize library_set_dependencies \
              queue_new_with_limit compute_encoder_new_with_dispatch_type \
              buffer_did_modify render_set_viewports render_set_scissors render_set_store render_set_depth_clip \
              blit_sync_resource blit_sync_texture debug_marker texture_swizzle_key command_buffer_may_write_texture function_constant_bytes function_visit_constants \
              compute_pipeline_new_with_binaries render_pipeline_new_with_binaries \
              device_max_compute_threads compute_pipeline_static_threadgroup_memory \
              compute_pipeline_reflection_with_binaries render_pipeline_reflection_with_binaries \
              binary_archive_add_compute_with_binaries binary_archive_add_render_with_binaries \
              device_function_handle visible_table_new visible_table_release visible_table_size visible_table_resource_id visible_table_set visible_tables_bind render_begin_parallel_children render_next_parallel_child render_set_depth_bounds \
              render_set_vertex_buffer_with_stride render_set_vertex_buffer_offset_with_stride render_set_vertex_bytes_with_stride \
              function_set_options pipeline_function_handle function_handle_release function_handle_matches \
              compute_pipeline_add_binary render_pipeline_add_binary render_pipeline_new_linkable device_working_set_budget \
              shared_event_attach device_linear_texel_size timestamp_frequency timestamp_sample_limit sample_timestamps \
              counter_samples_new counter_samples_release counter_samples_read counter_samples_invalidate \
              encoder_sample_timestamp blit_resolve_timestamps \
              mesh_pipeline_new render_set_object_memory render_draw_mesh \
              indirect_render_draw_mesh indirect_render_set_object_memory; do
  PRIVATE_BRIDGE_SYMBOLS+=(-unexported_symbol "_nmb_$helper")
done
for helper in NBDeviceArchitecture NBEncoderInfo NBParallelChild NBParallelRenderEncoder \
              NBReflectedBuffer NBReflectedTexture NBReflectedThreadgroup NBReflectedObjectPayload NBMeshRenderPipeline; do
  PRIVATE_BRIDGE_SYMBOLS+=(-unexported_symbol "_OBJC_CLASS_\$_$helper" -unexported_symbol "_OBJC_METACLASS_\$_$helper")
done
PRIVATE_BRIDGE_SYMBOLS+=(-unexported_symbol '_OBJC_IVAR_$_NBParallelChild.ended' \
                        -unexported_symbol '_OBJC_IVAR_$_NBParallelChild.recording' \
                        -unexported_symbol '_OBJC_IVAR_$_NBCommandBuffer.submissionWaitLogged' \
                        -unexported_symbol '_OBJC_IVAR_$_NBCommandBuffer.encodedSignals' \
                        -unexported_symbol '_OBJC_IVAR_$_NBCommandBuffer.completionDelivered')
if ! xcrun ld -arch arm64e -platform_version macos 14.0 27.2 -syslibroot "$SDK" -F "$D/package/NativeSoftMetal/frameworks" \
  -bundle -dead_strip -S "${PRIVATE_BRIDGE_SYMBOLS[@]}" -o "$EXE" "$O/plugin/plugin.o" "$O/plugin/frontend.o" ${EXTRA_OBJECTS[@]+"${EXTRA_OBJECTS[@]}"} "$BRIDGE" \
  -framework Foundation -framework Metal -framework IOSurface -framework IOKit -framework CoreFoundation -framework IOGPU \
  -lobjc -lc++ -lSystem -liconv > "$O/plugin/link.log" 2>&1; then
  cat "$O/plugin/link.log" >&2
  exit 1
fi
grep -v "was built for newer" "$O/plugin/link.log" || true
echo "$BRIDGE_ID" > "$O/plugin/bridge.src"
echo "linked $EXE"

# The GLSL frontend lives in Apple's compiler LLVM. Keep it in a clean child process.
xcrun clang++ -target arm64-apple-macos14.0 -std=c++17 -fobjc-arc -O2 -Wall -Wextra -Werror \
  -I "$P/frontend" -framework Foundation "$S/../host/glcoreir/nam-gl-compiler.mm" \
  -o "$(dirname "$EXE")/nam-gl-compiler"
