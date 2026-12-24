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

	// How a fluid looks; mirrored by BodyFluids::FluidLook
	struct Fluid
	{
		float3 Pigment;  // linear sRGB
		float Density;   // how fast it clouds with depth, per game unit
		float Roughness;
		float Opacity;  // 0 for a gel that skin shows through, 1 for one that hides it where it is thick
		float Lift;     // 1 where it only lightens what it lies on
		float pad;
	};

	// Top fluid index and residual jet film bit, laid out like Height
	Texture2D<uint> Kind : register(t117);
	StructuredBuffer<Fluid> Fluids : register(t118);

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

	// The first fluid looks as the settings say, the others as they were defined
	Fluid GetFluid(uint index)
	{
		Fluid fluid;
		fluid.Pigment = BlenderMaterial::Pigment;
		fluid.Density = SharedData::bodyFluidsSettings.Density;
		fluid.Roughness = SharedData::bodyFluidsSettings.Roughness;
		fluid.Opacity = 0.0;
		fluid.Lift = 1.0;
		fluid.pad = 0.0;
		[branch] if (index > 0)
			fluid = Fluids[index];
		fluid.Pigment = Color::LinearSRGBToWorking(fluid.Pigment);
		return fluid;
	}

	// Share of the light that fluid this deep scatters back before it reaches the skin, depth in game units
	float GetMilky(Fluid fluid, float depth)
	{
		return 1.0 - exp(-depth * fluid.Density);
	}

	// Scattering increases through the moving core.
	float GetSkinOpticalDepth(float depth)
	{
		return depth * lerp(0.85, 4.05, smoothstep(0.012, 0.045, depth));
	}

	float GetSkinRadius(float depth)
	{
		return saturate(depth / 0.044);
	}

	float GetSkinCloudiness(Fluid fluid, float depth, float scatter, bool torso, bool residual)
	{
		// Thin tracks retain pigment. Limit the optical path as repeated deposits overlap.
		if (residual) {
			float traceDepth = 2.4 * depth / (1.0 + depth / 0.055);
			return GetMilky(fluid, traceDepth) * lerp(scatter, 1.0, fluid.Opacity);
		}
		float opticalDepth = GetSkinOpticalDepth(depth);
		// A longer path through the core returns more diffuse light. Keep the rim clear.
		float core = smoothstep(0.014, 0.070, depth);
		if (torso) {
			opticalDepth += 2.3 * depth * core;
			scatter = lerp(scatter, max(scatter, 0.43), core);
		}
		float backscatter = scatter * lerp(0.36, 0.80, core);
		return GetMilky(fluid, opticalDepth) * lerp(backscatter, 1.0, fluid.Opacity);
	}

	float GetSkinWetness(float depth)
	{
		// The interface is continuous well before the film becomes opaque.
		return smoothstep(0.001, 0.0075, depth);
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

	float SampleSurfaceRoughness(Fluid fluid, float3 position, float3 dx, float3 dy, float depth, SamplerState samplerState)
	{
		float smoothCoat = smoothstep(0.008, 0.040, depth);
		float roughness = BlenderMaterial::SpecularRoughness + lerp(0.75, 0.58, smoothCoat) * fluid.Roughness;
		float4 surface = FluidMaterial.SampleGrad(samplerState, float3(frac(position.xy), 1), dx.xy, dy.xy);
		float variation = (surface.b - 0.14) * step(0.01, surface.b);
		return clamp(roughness + lerp(0.4, 0.2, smoothCoat) * variation, 0.045, 0.5);
	}

	// Colour of fluid that hides the skin it lies on
	float3 CoverSkin(Fluid fluid, float3 skin)
	{
		return lerp(fluid.Pigment, max(skin, fluid.Pigment), fluid.Lift);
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
	// and shapeSkin in x the share of its full depth it has there. shapeThickness also carries which fluid it is.
	// albedo comes in as the skin's where the shape lies on skin.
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
		float index = round(shapeThickness / BodyFluidsContact::FluidStride);
		shapeThickness = max(shapeThickness - index * BodyFluidsContact::FluidStride, 0.0);
		Fluid fluid = GetFluid(uint(index));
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
			cloud = GetMilky(fluid, lerp(depth, GetSkinOpticalDepth(depth), shapeSkin.y)) * lerp(response.Scatter, 1.0, fluid.Opacity);
			gel = fluid.Pigment * lerp(0.78, 1.0, cloud);
			roughness = SampleSurfaceRoughness(fluid, materialPosition, materialDx, materialDy, depth, filmSampler);
			// Scattering inside the gel does not remove Fresnel reflection at its free surface.
			wet = lerp(1.0, GetSkinWetness(shapeThickness), shapeSkin.y);
			gradient = response.Bump;
		}
		[branch] if (overSkin > 0.0)
		{
			// Match the same skin UVs and optical depth as the film as the bead flattens into it.
			float depth = BodyFluidsContact::CoatDepth(shapeThickness);
			float film = 0.0;
			[branch] if ((Permutation::ExtraFeatureDescriptor & Permutation::ExtraFeatureFlags::BFFilm) != 0)
				film = Height.SampleLevel(filmSampler, uv, 0);
			uint kind = film > 0.0 ? Kind.Load(int3(frac(uv) / SharedData::bodyFluidsSettings.TexelSize, 0)) : 0u;
			if ((kind & ~BodyFluidsContact::JetFilm) != uint(index))
				film = 0.0;
			float combinedDepth = max(depth, film);
			BlenderMaterial::Sample coat = BlenderMaterial::Evaluate(skinPosition, skinDx, skinDy, GetSkinRadius(combinedDepth));
			float coatCloud = GetSkinCloudiness(fluid, depth, BlenderMaterial::ScatterAt(coat.Cloud, GetSkinRadius(depth)), torso, false);
			if (film > 0.0) {
				bool residual = (kind & BodyFluidsContact::JetFilm) != 0;
				float filmCloud = GetSkinCloudiness(fluid, film, BlenderMaterial::ScatterAt(coat.Cloud, GetSkinRadius(film)), torso, residual);
#	if defined(BODY_FLUIDS_OPTICS)
				// SceneColor already contains the film. Add only the scattering needed to reach the denser layer.
				coatCloud = saturate((coatCloud - filmCloud) / max(1.0 - filmCloud, 1e-5));
#	else
				coatCloud = max(coatCloud, filmCloud);
#	endif
			}
			cloud = lerp(cloud, coatCloud, overSkin);
			float3 skin = DecodeAlbedo(albedo);
			float3 cover = CoverSkin(fluid, skin);
#	if !defined(BODY_FLUIDS_OPTICS)
			cover = lerp(skin, cover, coatCloud);
#	endif
			gel = lerp(gel, cover, overSkin);
			roughness = lerp(roughness, SampleSurfaceRoughness(fluid, skinPosition, skinDx, skinDy, combinedDepth, filmSampler), overSkin);
			wet = lerp(wet, GetSkinWetness(combinedDepth), overSkin);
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
		// Broaden subpixel reflections where the strand turns sharply across a pixel.
		float3 nx = ddx(shape);
		float3 ny = ddy(shape);
		float variance = min(0.0225, 0.25 * max(dot(nx, nx), dot(ny, ny)));
		layer.Roughness = sqrt(roughness * roughness + variance);
		albedo = EncodeAlbedo(gel);
		// The body of it is lit by a softened normal; its surface, which the highlight comes from, by its own
		normal = normalize(lerp(layer.Normal, -fromEye, Scatter * layer.Milky));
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
			uint kind = Kind.Load(int3(frac(uv) / texel, 0));
			Fluid fluid = GetFluid(kind & ~BodyFluidsContact::JetFilm);
			bool residual = (kind & BodyFluidsContact::JetFilm) != 0;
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
			layer.Milky = GetSkinCloudiness(fluid, height, response.Scatter, torso, residual);
			layer.Thickness = height;
			float coverage = smoothstep(0.001, 0.012, height);
			tilt.xyz *= coverage;
			layer.Wet = GetSkinWetness(height);
			layer.Roughness = SampleSurfaceRoughness(fluid, materialPosition, materialDx, materialDy, height, filmSampler);
			float2 bump = 0.16 * SharedData::bodyFluidsSettings.Relief * response.Bump;
			float4 detail = GetTilt(vertexNormal, positionDx, positionDy, bump.x, bump.y);
			layer.Normal = normalize(tilt.w * shapeNormal - tilt.xyz - detail.xyz * coverage);

			float3 skin = DecodeAlbedo(albedo);
			albedo = EncodeAlbedo(lerp(skin, CoverSkin(fluid, skin), layer.Milky));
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
