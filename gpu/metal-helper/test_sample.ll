; Test-only fragment: normalized view coordinates over a 64x64 attachment.
; Pair with the public colored_vertex fixture. No private metallib required.
target triple = "air64_v28-apple-ios26.0.0"

define <4 x float> @sample_quad(<4 x float> %position, ptr addrspace(1) %texture, ptr addrspace(2) %sampler) {
  %xy = shufflevector <4 x float> %position, <4 x float> poison, <2 x i32> <i32 0,i32 1>
  %uv = fmul <2 x float> %xy, <float 0.015625, float 0.015625>
  %sample = call { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1) %texture, ptr addrspace(2) %sampler, <2 x float> %uv, i1 true, <2 x i32> zeroinitializer, i1 false, float 0.0, float 0.0, i32 0)
  %color = extractvalue { <4 x float>, i8 } %sample, 0
  ret <4 x float> %color
}
declare { <4 x float>, i8 } @air.sample_texture_2d.v4f32(ptr addrspace(1), ptr addrspace(2), <2 x float>, i1, <2 x i32>, i1, float, float, i32)

!air.version = !{!0}
!air.fragment = !{!1}
!0 = !{i32 2,i32 8,i32 0}
!1 = !{ptr @sample_quad, !2, !4}
!2 = !{!3}
!3 = !{!"air.render_target",i32 0,i32 0,!"air.arg_type_name",!"float4"}
!4 = !{!5,!6,!7}
!5 = !{i32 0,!"air.position",!"air.center",!"air.no_perspective",!"air.arg_type_name",!"float4",!"air.arg_name",!"position"}
!6 = !{i32 1,!"air.texture",!"air.location_index",i32 3,i32 1,!"air.sample",!"air.arg_type_name",!"texture2d<float, sample>",!"air.arg_name",!"texture"}
!7 = !{i32 2,!"air.sampler",!"air.location_index",i32 1,i32 1,!"air.arg_type_name",!"sampler",!"air.arg_name",!"sampler"}
