#ifndef __BODY_FLUIDS_HLSLI__
#define __BODY_FLUIDS_HLSLI__

#include "BodyFluids/BlenderMaterial.hlsli"
#include "BodyFluids/Contact.hlsli"

// Shading for strands and for the film bound to bodies that carry fluid. The film stores the fluid's
// thickness in the body's UV layout, which determines its surface shape and how much skin shows through.
namespace BodyFluids
{
	// Thickness of the fluid, game units, laid out like the body's diffuse texture
	Texture2D<float> Height : register(t104);
	// The surface slice adds fine roughness variation to the procedural material.
	Texture2DArray<float4> FluidMaterial : register(t108);

	// Share of the light its surface reflects head on: a little more than water's
	static const float3 Reflectance = 0.025 * BlenderMaterial::SpecularTint;
	static const float SkinMaterialScale = 24.0;
	// Steepest the fluid's surface may tilt the normal, as rise over run
	static const float MaxSlope = 3.0;
	// Light scatters inside the fluid before it leaves, so its diffuse shading follows the fluid's surface only partly
	static const float DiffuseRelief = 0.35;
#	if defined(BODY_FLUIDS_VOLUME)
	// Light scatters about inside it, so it is lit this much of the way to evenly from every side; no more, or it
	// looks flat, like paint
	static const float Scatter = 0.25;
#	endif

	// Share of the light that fluid this deep scatters back before it reaches the skin, depth in game units
	float GetMilky(float depth)
	{
		return 1.0 - exp(-depth * SharedData::bodyFluidsSettings.Density);
	}

	// The thin film left by a run is mostly clear. Cloudiness builds up where gel gathers.
	float GetSkinOpticalDepth(float depth)
	{
		return depth * lerp(0.85, 4.05, smoothstep(0.012, 0.045, depth));
	}

	float GetSkinRadius(float depth)
	{
		return saturate(depth / 0.044);
	}

	float GetSkinCloudiness(float depth, float scatter, bool torso)
	{
		float opticalDepth = GetSkinOpticalDepth(depth);
		if (!torso)
			return 0.60 * GetMilky(opticalDepth) * scatter;

		// The torso's deeper deposits retain a milky center as the film thins at the rim.
		float core = smoothstep(0.007, 0.024, depth);
		float density = lerp(scatter, max(scatter, 0.43), core);
		return 0.80 * GetMilky(opticalDepth + 2.3 * depth * core) * density;
	}

	float GetSkinWetness(float depth, float reflection)
	{
		// The surface still reflects over a cloudy core.
		return smoothstep(0.001, 0.009, depth) * lerp(0.50, 1.0, reflection);
	}

	float3 GetPigment()
	{
		return Color::LinearSRGBToWorking(BlenderMaterial::Pigment);
	}

	float3 DecodeAlbedo(float3 albedo)
	{
#	if defined(TRUE_PBR)
		return Color::PBRMaterialToLinear(albedo);
#	elif defined(ENABLE_LL)
		return albedo;
#	else
		return TransferFunctions::SRGBToLinear(albedo);
#	endif
	}

	float3 EncodeAlbedo(float3 albedo)
	{
#	if defined(TRUE_PBR)
		return Color::LinearToPBRMaterial(albedo);
#	elif defined(ENABLE_LL)
		return albedo;
#	else
		return TransferFunctions::LinearToSRGB(albedo);
#	endif
	}

	float SampleSurfaceRoughness(float3 position, float3 dx, float3 dy, SamplerState samplerState)
	{
		float roughness = BlenderMaterial::SpecularRoughness + 0.75 * SharedData::bodyFluidsSettings.Roughness;
		float4 surface = FluidMaterial.SampleGrad(samplerState, float3(frac(position.xy), 1), dx.xy, dy.xy);
		return clamp(roughness + 0.4 * (surface.b - 0.14) * step(0.01, surface.b), 0.045, 0.5);
	}

	float3 ScatterOverSkin(float3 skin, float3 pigment, float coverage)
	{
		return lerp(skin, max(skin, pigment), coverage);
	}

	struct Layer
	{
		float Wet;      // strength of the fluid's surface reflection
		float Milky;    // share of the light that the fluid scatters back before it reaches the skin
		float3 Normal;  // of the fluid's surface, world space
		float Roughness;
		float Thickness;
	};

	// How a height that changes by heightDx and heightDy from one pixel to the next tilts a surface: xyz is
	// taken from the normal scaled by w, the area a pixel spans
	float4 GetTilt(float3 normal, float3 positionDx, float3 positionDy, float heightDx, float heightDy)
	{
		float3 crossX = cross(positionDy, normal);
		float3 crossY = cross(normal, positionDx);
		float area = dot(positionDx, crossX);
		float3 gradient = sign(area) * (heightDx * crossX + heightDy * crossY);
		area = max(abs(area), 1e-12);
		return float4(gradient * min(1.0, MaxSlope * area / max(length(gradient), 1e-12)), area);
	}

	// Gives the skin the fluid's colour and turns its normal partly to the fluid's surface.
	// With BODY_FLUIDS_VOLUME what is drawn is fluid standing off the skin, as a shape of its own: shapeNormal
	// is that shape's normal, shapeCoordinate a position that stays with the fluid as it moves, in game units,
	// shapeSkin in y how far it lies on something, from 0 in the air, and in z how much of what it lies on is
	// skin. shapeThickness is half its thickness in the air and how deep it stands where it lies, in game units,
	// and shapeSkin in x the share of its full depth it has there. albedo comes in as the skin's where the shape
	// lies on skin.
	Layer GetLayer(inout float3 albedo, inout float3 normal, inout float3 vertexNormal, float2 uv, float3 worldPosition, float3 shapeNormal, float shapeThickness, float3 shapeCoordinate, float3 shapeSkin, SamplerState filmSampler)
	{
		Layer layer;
		layer.Wet = 0.0;
		layer.Milky = 0.0;
		layer.Normal = normal;
		layer.Roughness = SharedData::bodyFluidsSettings.Roughness;
		layer.Thickness = 0.0;

		float3 positionDx = ddx(worldPosition);
		float3 positionDy = ddy(worldPosition);
		bool torso = (Permutation::ExtraFeatureDescriptor & Permutation::ExtraFeatureFlags::BFTorso) != 0;

#	if defined(BODY_FLUIDS_VOLUME)
		float3 shape = normalize(shapeNormal);
		float3 fromEye = normalize(worldPosition);
		float overSkin = shapeSkin.y * shapeSkin.z;
		float3 pigment = GetPigment();
		float3 materialPosition = shapeCoordinate * float3(1.2, 2.5, 2.5);
		float3 materialDx = ddx(materialPosition);
		float3 materialDy = ddy(materialPosition);
		float3 skinPosition = float3(uv * SkinMaterialScale, 0.37);
		float3 skinDx = ddx(skinPosition);
		float3 skinDy = ddy(skinPosition);
		float2 gradient = 0.0;
		float3 gel = 0.0;
		float cloud = 0.0;
		float roughness = 0.0;
		float wet = 0.0;
		[branch] if (overSkin < 1.0)
		{
			float facing = saturate(abs(dot(shape, fromEye)));
			float radius = lerp(facing, shapeSkin.x, shapeSkin.y);
			BlenderMaterial::Sample response = BlenderMaterial::Evaluate(materialPosition, materialDx, materialDy, radius);
			float depth = 2.0 * shapeThickness * lerp(facing, 1.0, shapeSkin.y);
			cloud = GetMilky(lerp(depth, GetSkinOpticalDepth(depth), shapeSkin.y)) * response.Scatter;
			gel = pigment * lerp(0.78, 1.0, cloud);
			roughness = SampleSurfaceRoughness(materialPosition, materialDx, materialDy, filmSampler);
			// Scattering inside the gel does not remove Fresnel reflection at its free surface.
			wet = lerp(1.0, smoothstep(0.001, 0.012, shapeThickness), shapeSkin.y);
			gradient = response.Bump;
		}
		[branch] if (overSkin > 0.0)
		{
			// Match the same skin UVs and optical depth as the film as the bead flattens into it.
			float depth = BodyFluidsContact::CoatDepth(shapeThickness);
			float film = 0.0;
			[branch] if ((Permutation::ExtraFeatureDescriptor & Permutation::ExtraFeatureFlags::BFFilm) != 0)
				film = Height.SampleLevel(filmSampler, uv, 0);
			float combinedDepth = max(depth, film);
			BlenderMaterial::Sample coat = BlenderMaterial::Evaluate(skinPosition, skinDx, skinDy, GetSkinRadius(combinedDepth));
			float coatCloud = GetSkinCloudiness(combinedDepth, coat.Scatter, torso);
			cloud = lerp(cloud, coatCloud, overSkin);
#	if defined(BODY_FLUIDS_OPTICS)
			gel = lerp(gel, max(DecodeAlbedo(albedo), pigment), overSkin);
#	else
			gel = lerp(gel, ScatterOverSkin(DecodeAlbedo(albedo), pigment, coatCloud), overSkin);
#	endif
			roughness = lerp(roughness, SampleSurfaceRoughness(skinPosition, skinDx, skinDy, filmSampler), overSkin);
			wet = lerp(wet, GetSkinWetness(combinedDepth, coat.Reflect), overSkin);
			gradient = lerp(gradient, coat.Bump * smoothstep(0.001, 0.012, depth), overSkin);
		}
		gradient *= 0.16 * SharedData::bodyFluidsSettings.Relief;
		float4 tilt = GetTilt(shape, positionDx, positionDy, gradient.x, gradient.y);
		layer.Normal = normalize(tilt.w * shape - tilt.xyz);
		layer.Milky = cloud;
		layer.Thickness = shapeThickness;
#	if defined(BODY_FLUIDS_OPTICS)
		// A settled coating already uses the skin film's optical depth for scattering.
		layer.Thickness *= 1.0 - overSkin;
#	endif
		layer.Wet = wet;
		layer.Roughness = roughness;
		albedo = EncodeAlbedo(gel);
		// The body of it is lit by a softened normal; its surface, which the highlight comes from, by its own
		normal = normalize(lerp(layer.Normal, -fromEye, Scatter * lerp(1.0, layer.Milky, shapeSkin.y)));
		vertexNormal = layer.Normal;
#	else
		float2 uvDx = ddx(uv);
		float2 uvDy = ddy(uv);
		float height = 0.0;
		[branch] if ((Permutation::ExtraFeatureDescriptor & Permutation::ExtraFeatureFlags::BFFilm) != 0)
			height = Height.SampleLevel(filmSampler, uv, 0);

		[branch] if (height > 0.0)
		{
			float texel = SharedData::bodyFluidsSettings.TexelSize;
			// Over a span of three texels, so the surface is as smooth as a liquid's
			float span = 1.5 * texel;
			float2 slope = SharedData::bodyFluidsSettings.Relief *
			               float2(
							   Height.SampleLevel(filmSampler, uv + float2(span, 0.0), 0) - Height.SampleLevel(filmSampler, uv - float2(span, 0.0), 0),
							   Height.SampleLevel(filmSampler, uv + float2(0.0, span), 0) - Height.SampleLevel(filmSampler, uv - float2(0.0, span), 0)) /
			               (2.0 * span);

			// The slope across the texture as a slope of the surface, from how position and texture
			// coordinate change across the screen
			float4 tilt = GetTilt(vertexNormal, positionDx, positionDy, dot(slope, uvDx), dot(slope, uvDy));
			// A pixel that spans several texels would pick a slope at random
			tilt.xyz *= saturate(2.0 * texel / max(max(length(uvDx), length(uvDy)), 1e-12));

			float3 materialPosition = float3(uv * SkinMaterialScale, 0.37);
			float3 materialDx = float3(uvDx * SkinMaterialScale, 0.0);
			float3 materialDy = float3(uvDy * SkinMaterialScale, 0.0);
			BlenderMaterial::Sample response = BlenderMaterial::Evaluate(materialPosition, materialDx, materialDy, GetSkinRadius(height));
			layer.Milky = GetSkinCloudiness(height, response.Scatter, torso);
			layer.Thickness = height;
			float coverage = smoothstep(0.001, 0.012, height);
			layer.Wet = GetSkinWetness(height, response.Reflect);
			layer.Roughness = SampleSurfaceRoughness(materialPosition, materialDx, materialDy, filmSampler);
			float2 bump = 0.16 * SharedData::bodyFluidsSettings.Relief * response.Bump;
			float4 detail = GetTilt(vertexNormal, positionDx, positionDy, bump.x, bump.y);
			layer.Normal = normalize(tilt.w * normal - tilt.xyz - detail.xyz * coverage);

			albedo = EncodeAlbedo(ScatterOverSkin(DecodeAlbedo(albedo), GetPigment(), layer.Milky));
			normal = normalize(tilt.w * normal - tilt.xyz * (DiffuseRelief * layer.Milky));
		}
#	endif
		return layer;
	}

	// Light the fluid scatters back never reaches the skin, so the skin does not scatter it
	void ShadeSurface(Layer layer, inout float4 masks)
	{
		masks.x *= 1.0 - layer.Milky * layer.Milky;
	}
}

#endif  // __BODY_FLUIDS_HLSLI__
