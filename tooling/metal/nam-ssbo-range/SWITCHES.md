# NativeAdrenoMetal final18 defaults

The merged window drawable broker, GL upstream selectors, WebGPU support, AIR inline assembly, catalogue ports, Blender sampler optimization, OpenCL source compilation and stride-aware vertex bindings are enabled in the shipped implementation. The caller family policy is always enabled. It retains the existing Maps, MapKit, VectorKit and RenderBox exclusions.

The release continues to use the final17 defaults for perf7 fetch-only raster ordering, Core Image device library descriptors, GLCoreIR, GL AIR prefix aliases and Blender array buffer element layout. Their inherited diagnostic controls are `NAM_PERF7_RASTER_ORDER_FETCH_ONLY`, `NAM_DEVICE_LIBRARY_DESCRIPTOR`, `NAM_GL_COREIR`, `NAM_GL_AIR_PREFIX` and `NAM_ARRAY_BUFFER_ELEMENT_LAYOUT`. A previous installation's saved values for the retired switches have no effect on final18.

The release kit's own tablet acceptance instructions (`tablet-kit/final18/TABLET.md` in the build job tree) are not part of this source tree. Older component fixtures may use a setting to drive the expected result for a predecessor build.
