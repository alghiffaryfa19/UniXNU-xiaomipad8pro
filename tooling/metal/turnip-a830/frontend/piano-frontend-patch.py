#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
# Copyright (c) 2026, Leo Zhang. All rights reserved.
# piano: the frontend edits of build-metal-plugin.sh, as a file; an edit whose anchor this NativeMetal (fb063de) lacks is skipped
import sys
s = open(sys.argv[1]).read()
for old, new in [
    (' NBHeap *heap=[NBHeap new];heap.handle=handle;',
     ' NBLOG(@"native-metal: heap %lu bytes type %ld options %lx -> %llu",(unsigned long)d.size,(long)d.type,(unsigned long)d.resourceOptions,'
     'nmb_heap_size(handle));\n NBHeap *heap=[NBHeap new];heap.handle=handle;'),
    # The encoding thread (NativeMetal fd9fbe1: the runtime's half of each encoder call on a thread of its own, fed in batches) in
    # WindowServer as in backboardd, the render server it was made for; /private/var/ngpu/debug/no-encode-thread turns it off.
    ('                                (isRenderServer() || access("/private/var/ngpu/debug/encode-thread",F_OK)==0);',
     '                                (isRenderServer() || !strcmp(getprogname(),"WindowServer") ||\n'
     '                                 access("/private/var/ngpu/debug/encode-thread",F_OK)==0);'),
    # The runtime converts a two-plane YCbCr texture on the CPU at every encoder that uses it (planes copied to staging, then a
    # dispatch): WindowServer's 4096x2160 wallpaper frames (YCBCR8_444_2P) took the 4 GiB guest into jetsam. Above 1 Mpx it is
    # refused here; the server has no other way to draw the wallpaper (refused, the desktop is never repainted where windows moved
    # off it), so the 8-bit formats are converted once per surface contents before this (the frontend's convertedYCbCrTexture) and
    # only the others still reach this refusal; the small backdrop samples (512x512) are made.
    # Where the runtime reads 4:2:0 planes in place (METAL2VULKAN_YCBCR_PLANES_ONLY, set for WindowServer by the plugin; patches/
    # metal2vulkan-macos/0001), YCBCR8_420_2P and YCBCR10_420_2P (500, 505) over plane 0 go to it: neither converted on the CPU nor refused.
    (' if(id<MTLTexture> converted=convertedYCbCrTexture(self,d,surface,plane))return converted;\n',
     ' static const bool planesInPlace=getenv("METAL2VULKAN_YCBCR_PLANES_ONLY")!=nullptr;\n'
     ' const bool inPlace=planesInPlace && plane==0 && (d.pixelFormat==500 || d.pixelFormat==505);\n'
     ' if(inPlace){static std::atomic<unsigned> made;if(made++<4)NBLOG(@"native-metal: surface texture %lux%lu YCbCr format %lu read in place",'
     '(unsigned long)d.width,(unsigned long)d.height,(unsigned long)d.pixelFormat);}\n'
     ' if(id<MTLTexture> converted=inPlace?nil:convertedYCbCrTexture(self,d,surface,plane))return converted;\n'),
    # Such a texture reads the video frame's own pages when the GPU runs a pass that samples it (no copy), so its surface is counted in
    # use from the commit of each command buffer that binds it until that command buffer completes: a decoder's pool reuses a surface no
    # one uses, and wrote the next frame into one a lock-screen pass was still reading (black bands a CTU row high). Counted for the
    # texture's life instead, every pool surface stayed in use (WindowServer keeps a texture of each), and the decoder, out of
    # surfaces, showed grey frames but for what moved.
    ('@property(nonatomic,strong) NSMutableSet *surfaces;',
     '@property(nonatomic,strong) NSMutableSet *surfaces;\n@property(nonatomic,strong) NSMutableArray *surfacesInUse;'),
    ('  flushSurfaces(_surfaces);\n  if(gLogTextures)dumpSurfacesOnce(_surfaces,_resourceOwners);\n',
     '  flushSurfaces(_surfaces);\n'
     '  if(getenv("METAL2VULKAN_YCBCR_PLANES_ONLY"))for(NBTexture *texture in _surfaces)\n'
     '   if(texture.surface && (texture.descriptor.format==500 || texture.descriptor.format==505)) {\n'
     '    if(!_surfacesInUse)_surfacesInUse=[NSMutableArray array];\n'
     '    IOSurfaceIncrementUseCount(texture.surface);[_surfacesInUse addObject:texture];\n'
     '   }\n'
     '  if(gLogTextures)dumpSurfacesOnce(_surfaces,_resourceOwners);\n'),
    (' [_surfaces removeAllObjects];[_writtenSurfaces removeAllObjects];[_resourceOwners removeAllObjects];\n',
     ' for(NBTexture *texture in _surfacesInUse)IOSurfaceDecrementUseCount(texture.surface);\n _surfacesInUse=nil;\n'
     ' [_surfaces removeAllObjects];[_writtenSurfaces removeAllObjects];[_resourceOwners removeAllObjects];\n'),
    (' NmbTextureDescriptor descriptor;if(!buffer || !textureDescriptor(d,&descriptor))return nil;\n const uint64_t base=(uintptr_t)IOSurfaceGetBaseAddress(surface),',
     ' NmbTextureDescriptor descriptor;if(!buffer || !textureDescriptor(d,&descriptor))return nil;\n'
     ' if(d.pixelFormat>=500 && d.pixelFormat<600 && (uint64_t)d.width*d.height>1024*1024 &&\n'
     '    !(getenv("METAL2VULKAN_YCBCR_PLANES_ONLY") && plane==0 && (d.pixelFormat==500 || d.pixelFormat==505))){\n'
     '  static std::atomic<unsigned> refusals;   // the server asks again at every frame\n'
     '  if(refusals++<4)NBLOG(@"native-metal: surface texture refused: %lux%lu YCbCr format %lu converts on the CPU",(unsigned long)d.width,'
     '(unsigned long)d.height,(unsigned long)d.pixelFormat);\n'
     '  return nil;}\n'
     ' const uint64_t base=(uintptr_t)IOSurfaceGetBaseAddress(surface),'),
]:
    if s.count(old) != 1:
        print('piano: frontend edit skipped (not in this NativeMetal):', old.strip().splitlines()[0][:90], file=sys.stderr)
        continue
    s = s.replace(old, new)
# NMB_FRAME_ROWS=1 (diagnostics, research/debug-2026-10-27): WindowServer's telemetry table every 20 s without NATIVE_METAL_TIMING in
# its launchd job, and each K row (a commit) with its GPU time (GPUEndTime - GPUStartTime) and its encoding (command buffer made to commit).
import os
if os.environ.get('NMB_FRAME_ROWS') == '1':
    for old, new in [
        (' if(!getenv("NATIVE_METAL_TIMING"))return;\n',
         ' if(!getenv("NATIVE_METAL_TIMING") && strcmp(getprogname(),"WindowServer"))return;\n'),
        ('struct CommitRecord {uint64_t committedUs=0,callbackUs=0,ageUs=0;',
         'struct CommitRecord {uint64_t committedUs=0,callbackUs=0,ageUs=0,gpuUs=0;'),
        (' {\n  const uint64_t took=nowUs()-commandBuffer.committedUs;\n',
         ' {\n  const uint64_t took=nowUs()-commandBuffer.committedUs;\n'
         '  const double gpuSeconds=[commandBuffer GPUEndTime]-[commandBuffer GPUStartTime];\n'),
        ('  if(r.index==commandBuffer.commitIndex) {\n   r.callbackUs=took;\n',
         '  if(r.index==commandBuffer.commitIndex) {\n   r.callbackUs=took;r.gpuUs=gpuSeconds>0?(uint64_t)(gpuSeconds*1e6):0;\n'),
        ('   row("K%u t=%llu.%03llus rp%u dr%u kpx%llu cs%u bl%u ctc=%lluus",',
         '   row("K%u t=%llu.%03llus rp%u dr%u kpx%llu cs%u bl%u ctc=%lluus gpu=%lluus enc=%lluus",'),
        ('(unsigned long long)(r.work.pixels>>10),r.work.dispatches,r.work.blits,(unsigned long long)r.callbackUs);',
         '(unsigned long long)(r.work.pixels>>10),r.work.dispatches,r.work.blits,(unsigned long long)r.callbackUs,(unsigned long long)r.gpuUs,'
         '(unsigned long long)r.ageUs);'),
    ]:
        assert s.count(old) == 1, old
        s = s.replace(old, new)
open(sys.argv[2], 'w').write(s)
