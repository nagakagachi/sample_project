#define NGL_SHADER_MTL_PASS_WIREFRAME

#include "../mtl_instance_transform_buffer.hlsli"
#include "../mtl_pass_base_pixel_code.hlsli"
#include "../mtl_pass_base_geometry_code.hlsli"

float4 main_ps(VS_OUTPUT input) : SV_Target0
{
    // 深度パスと同じ不透明度判定を使う。
    const MtlPsOutput material = MtlPsEntryPoint(GenerateMtlPsInputFromVsOutput(input));
    clip(material.opacity > 0.0 ? 1.0 : -1.0);
    return float4(0.05, 0.9, 0.85, 1.0);
}
