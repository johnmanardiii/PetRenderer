
// slangc albedo_model.slang -target spirv -o albedo_model.vert.spv -entry vertexMain -matrix-layout-column-major
// slangc albedo_model.slang -target spirv -o albedo_model.frag.spv -entry fragmentMain -matrix-layout-column-major
struct Vertex
{
    float3 pos;
    float u;
    float3 norm;
    float v;
};

struct ModelData
{
    StructuredBuffer<Vertex> vertices;
    Sampler2D<float3> colorMap;
};

ParameterBlock<ModelData> modelData;

// push constants
struct PushConstants
{
    matrix<float, 4, 4> MVP;
};

struct VSOutput
{
    float4 Pos : SV_POSITION;
    float2 UV;
};

[[vk::push_constant]] uniform PushConstants matAndVertexBuff;

[shader("vertex")]
VSOutput vertexMain(uint instanceID : SV_VertexID)
{
    VSOutput output;
    Vertex v = modelData.vertices[instanceID];
    output.Pos = mul(matAndVertexBuff.MVP, float4(v.pos, 1.0f));
    output.UV = float2(v.u, v.v);
    return output;
}

[shader("fragment")]
float4 fragmentMain (VSOutput input)
{
    // #JOHN - confused... is this always vec4? 
    float3 color = modelData.colorMap.Sample(input.UV);
    // return normal as color for now
    return float4(color, 1.0f);
}