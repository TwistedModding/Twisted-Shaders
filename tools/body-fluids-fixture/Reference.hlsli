// Optical comparison scene. The game shader supplies thickness, cloudiness, and surface normals.
Texture2D<float4> OpaqueReference : register(t5);
static const float2 ReferenceSize = float2(4.5, 2.6);
static const float2 ReferenceFraming = float2(0.65, 0.87);

float ReferenceRun(float2 uv, float center, float start, float end, float phase)
{
	float along = saturate((uv.y - start) / (end - start));
	float active = smoothstep(start, start + 0.035, uv.y) * (1.0 - smoothstep(end - 0.048, end, uv.y));
	float lateral = center + 0.020 * sin(9.0 * along + phase) + 0.007 * sin(18.0 * along + phase);
	float width = lerp(0.022, 0.005, along);
	float shoulder = (uv.x - lateral) / width;
	float core = exp(-2.4 * shoulder * shoulder);
	return active * (0.012 * exp(-0.62 * shoulder * shoulder) + lerp(0.048, 0.027, along) * core);
}

[numthreads(8, 8, 1)]
void MakeReferenceFilm(uint2 at : SV_DispatchThreadID)
{
	float2 uv = (at + 0.5) / BodyFluids::AtlasSize;
	float2 pool = (uv - float2(0.48, 0.28)) / float2(0.13, 0.089);
	float puddle = 0.084 * exp(-3.4 * dot(pool, pool));
	float rivulets = ReferenceRun(uv, 0.394, 0.24, 0.71, 1.6) +
		ReferenceRun(uv, 0.494, 0.22, 0.86, 0.5) +
		ReferenceRun(uv, 0.557, 0.30, 0.61, 3.7) +
		0.54 * ReferenceRun(uv, 0.624, 0.31, 0.75, 2.0);
	Film[at] = length(float2(puddle, rivulets));
}

float3 ReferenceSurface(float2 uv)
{
	float2 xy = (uv - 0.5) * ReferenceSize * float2(1, -1);
	if (ReferenceSurfaceRig == 1)
		return float3(xy, 7.1 - sqrt(3.1 * 3.1 - dot(xy, xy)));
	if (ReferenceSurfaceRig == 2)
		return float3(xy, 4.0 + 0.18 * xy.x - 0.26 * xy.y);
	return float3(xy, 4.0 + 0.115 * xy.x * xy.x + 0.21 * xy.y * xy.y);
}

float3 ReferenceNormal(float2 uv)
{
	float3 p = ReferenceSurface(uv);
	if (ReferenceSurfaceRig == 1)
		return normalize(p - float3(0, 0, 7.1));
	if (ReferenceSurfaceRig == 2)
		return normalize(float3(0.18, -0.26, -1.0));
	return normalize(float3(0.23 * p.x, 0.42 * p.y, -1.0));
}

static const float3 ReferenceKey = float3(-0.40, 0.54, -0.74);

RenderSample ReferenceSkinPS(float4 pixel : SV_Position, out float depth : SV_Depth)
{
	float2 uv = 0.5 + (pixel.xy / OutputSize - 0.5) * ReferenceFraming;
	float3 normal = ReferenceNormal(uv);
	float diffuse = saturate(dot(normal, normalize(ReferenceKey)));
	float freckles = BodyFluids::BlenderMaterial::Perlin(float3(uv * float2(170.0, 118.0), 0.36)).x;
	float pigment = BodyFluids::BlenderMaterial::Perlin(float3(uv * float2(15.0, 9.0), 0.75)).x;
	float3 skin = lerp(float3(0.44, 0.22, 0.145), float3(0.70, 0.36, 0.23), 0.61 + 0.26 * pigment + 0.13 * freckles);
	RenderSample result = (RenderSample)0;
	result.Color = float4(skin * (0.38 + 1.4 * diffuse), 1.0);
	result.Normal = float4(normal, 0.6);
	float3 position = ReferenceSurface(uv);
	float z = position.z;
	depth = mul(Projection(), float4(position, 1.0)).z;
	result.Optics = float4(0.0, z, z, 1.0);
	return result;
}

float3 ReferenceSlopeCovariance(float2 direction)
{
	return float3(direction.x * direction.x, direction.x * direction.y, direction.y * direction.y);
}

float3 ReferenceSpecular(float3 normal, float2x3 tangentFrame, float3 normalCovariance, float3 light, float3 stripExtent, float roughness)
{
	const float3 view = float3(0, 0, -1);
	float3 lightDirection = normalize(light);
	float3 halfSum = view + lightDirection;
	float3 halfVector = normalize(halfSum);
	float nl = saturate(dot(normal, lightDirection));
	float nv = max(saturate(dot(normal, view)), 1e-4);
	float nh = dot(normal, halfVector);
	float vh = saturate(dot(view, halfVector));
	float alphaSquared = roughness * roughness * roughness * roughness;

	// Project the key's extent through both normalizations into the half-vector tangent plane.
	float3 lightOffset = (stripExtent - lightDirection * dot(lightDirection, stripExtent)) / length(light);
	float3 halfOffset = (lightOffset - halfVector * dot(halfVector, lightOffset)) / length(halfSum);
	float3 emitterCovariance = ReferenceSlopeCovariance(mul(tangentFrame, halfOffset)) / 3.0;
	// Near its peak, GGX has the curvature of a Gaussian with variance alpha^2 / 4.
	float3 shape = float3(alphaSquared, 0.0, alphaSquared) + 4.0 * (normalCovariance + emitterCovariance);
	float alphaX = sqrt(shape.x);
	float shear = shape.y / alphaX;
	float alphaY = sqrt(max(alphaSquared, shape.z - shear * shear));
	float2 slope = mul(tangentFrame, halfVector);
	slope.x /= alphaX;
	slope.y = (slope.y - shear * slope.x) / alphaY;
	float d = nh * nh + dot(slope, slope);
	float distribution = rcp(3.14159265 * alphaX * alphaY * d * d);
	float visibility;
	float3 fresnel;
	DirectSpecularFactors(nl, nv, vh, alphaSquared, visibility, fresnel);
	return fresnel * distribution * visibility * nl;
}

float3 ReferenceReflection(float3 normal, BodyFluids::Layer layer)
{
	float3 tangent = normalize(cross(abs(normal.x) < 0.9 ? float3(1, 0, 0) : float3(0, 1, 0), normal));
	float2x3 tangentFrame = float2x3(tangent, cross(normal, tangent));
	float2 dx = mul(tangentFrame, ddx_fine(normal));
	float2 dy = mul(tangentFrame, ddy_fine(normal));
	float3 normalCovariance = (ReferenceSlopeCovariance(dx) + ReferenceSlopeCovariance(dy)) / 12.0;
	float3 key = ReferenceSpecular(normal, tangentFrame, normalCovariance, ReferenceKey, float3(0.26, 0.06, 0.0), layer.Roughness);
	float3 fill = ReferenceSpecular(normal, tangentFrame, normalCovariance, float3(0.42, -0.24, -0.88), 0.0, layer.Roughness);
	return layer.Wet * (2.56 * key + 1.28 * fill);
}

RenderSample ReferenceWetPS(float4 pixel : SV_Position)
{
	float2 screenUV = pixel.xy / OutputSize;
	float2 uv = 0.5 + (screenUV - 0.5) * ReferenceFraming;
	float3 position = ReferenceSurface(uv);
	float3 skinNormal = ReferenceNormal(uv);
	float3 albedo = 0.0;
	float3 normal = skinNormal;
	BodyFluids::Layer layer = BodyFluids::GetLayer(albedo, normal, skinNormal, uv, position, skinNormal, 0, 0, 0, FilmSampler);
	float3 background = OpaqueReference.Load(int3(pixel.xy, 0)).rgb;
	float weight = smoothstep(0.0005, 0.009, layer.Thickness);
	float3 ray = refract(float3(0, 0, 1), layer.Normal, 1.0 / 1.36);
	float2 displacement = ray.xy * layer.Thickness * float2(1, -1) / (ReferenceSize * ReferenceFraming);
	float3 refracted = OpaqueReference.SampleLevel(FilmSampler, saturate(screenUV + displacement), 0).rgb;
	float cosine = saturate(-layer.Normal.z);
	float3 interfaceReflection = BodyFluids::Reflectance + (1.0 - BodyFluids::Reflectance) * pow(1.0 - cosine, 5);
	// Beer-Lambert extinction and a single-scattering estimate from the production layer.
	float3 transmission = exp(-layer.Thickness * float3(0.42, 0.79, 1.25)) * (1.0 - layer.Milky);
	float diffuse = 0.42 + 0.94 * saturate(dot(normal, normalize(ReferenceKey)));
	float3 scatter = BodyFluids::GetFluid(0).Pigment * layer.Milky * diffuse;
	float3 specular = ReferenceReflection(layer.Normal, layer);
	float3 optical = (refracted * transmission + scatter) * (1.0 - interfaceReflection) + specular;
	RenderSample result;
	result.Color = float4(lerp(background, optical, weight), 1.0);
	result.Normal = float4(layer.Normal, layer.Roughness);
	result.Water = float4(layer.Thickness, layer.Milky, dot(specular, float3(0.2126, 0.7152, 0.0722)), weight);
	float opacity = 1.0 - dot(transmission * (1.0 - interfaceReflection), float3(0.2126, 0.7152, 0.0722));
	result.Optics = float4(opacity * weight, position.z, position.z + skinNormal.z * layer.Thickness, weight);
	return result;
}
