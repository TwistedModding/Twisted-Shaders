#pragma once

#include <future>

#include "BodyFluidsClients.h"
#include "Buffer.h"
#include "Feature.h"
#include "Utils/D3D.h"
#include "Utils/Particles.h"

/**
 * @brief Fluid on characters and round them: strands of it in the air, and what they leave lying on skin.
 *
 * What lets fluid out, where, and what it looks like is up to other mods, through CSBodyFluidsAPI.h. They start
 * emitters: a jet, a run of pulses each of which lets out a strand; a pool, which gathers and pours out each time
 * enough has; or a burst of loose drops. An emitter moves with a node of a character, or stays at a place in the
 * world. Every point of fluid knows which fluid it is. The one numbered 0 looks as the settings say; the others as
 * they were defined.
 *
 * Each part of a character that can carry fluid, its body, its head and its hands, has a film: a map of
 * how thick the fluid lies, in game units, laid out like that part's texture, so the fluid stays where it
 * is on the skin however the body moves. The film is bound to the pixel shader (t104) for the Lighting
 * draws of that part, and the BODY_FLUIDS define shades the skin under it as liquid. Fluid is put into a film by
 * splats, which a compute shader adds to the map before the frame is drawn. Where any but the first fluid has been
 * laid in a film, a second map (t117) has the number of the fluid on top there.
 *
 * To know where a body's skin is, the body is drawn a second time, right after its own draw and with the
 * same vertex shader, into an atlas: the position of each point of the texture, laid out like the film.
 *
 * A strand is a chain of points that fly, stretch and tear, and that land on a body. There they spread, run down
 * the skin leaving a trail in the film, and drip from where the skin faces down. A compute shader finds where a flight ends, and how the skin lies under a
 * point, against the atlases. Strands are drawn as tubes with the skin's own shaders, so they are lit as
 * the body is; a point lying on skin is placed from the atlas each frame, so it moves with the skin.
 *
 * Fluid that meets anything else first lands on it: the world, or what a character wears. That is found
 * against the frame's depth, which the depth pass leaves before anything else is drawn. Whose pixel it is
 * comes from a mask the draws of the characters near the emitter are drawn into again; there it lies still in
 * the space of the nearest bone of that character's skeleton, and anywhere else it lies still in the world.
 * Without a film it leaves no trail, and it is looked at again now and then to keep it on what it lies on.
 *
 * Fluid that starts inside a body is not drawn once that is known. How much of it there was is told to whoever
 * let it out.
 */
struct BodyFluids : Feature
{
	virtual inline std::string GetName() override { return "Body Fluids"; }
	virtual inline std::string GetDisplayName() override { return T("feature.body_fluids.name", "Body Fluids"); }
	virtual inline std::string GetShortName() override { return "BodyFluids"; }
	virtual inline std::string_view GetShaderDefineName() override { return "BODY_FLUIDS"; }
	virtual inline bool HasShaderDefine(RE::BSShader::Type t) override { return t == RE::BSShader::Type::Lighting; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kCharacters; }

	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return { T("feature.body_fluids.description", "Fluid on characters: strands that fly, land and stay on the skin, shaded as liquid."),
			{ T("feature.body_fluids.key_feature_1", "Fluid flies as strands that stretch and tear, and lands where it meets a body."),
				T("feature.body_fluids.key_feature_2", "Fluid on skin has real thickness and stays in place as the body moves and deforms."),
				T("feature.body_fluids.key_feature_3", "Other mods decide what is let out and where, with fluids of their own colour and thickness.") } };
	}

	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void RestoreDefaultSettings() override;
	virtual void ClearShaderCache() override;

	/** @brief Installs the BSLightingShader geometry hooks and the render pass hook. */
	virtual void PostPostLoad() override;
	/** @brief Installs the draw hook that redraws bodies into their atlas. */
	virtual void SetupResources() override;
	/** @brief Moves the strands on by a frame, and adds the splats waiting for each film to its map. */
	virtual void Prepass() override;
	/** @brief Drops all fluid: the characters it belongs to are gone. */
	virtual void GameReset() override;

	/** @brief Binds the film of the body the draw that follows belongs to. */
	void BSLightingShader_SetupGeometry(const RE::BSRenderPass* a_pass);
	/** @brief Ends the draw that BSLightingShader_SetupGeometry began, and draws the strands that body carries. */
	void BSLightingShader_RestoreGeometry();
	/** @brief Composites raised fluid over the lit opaque scene. */
	void CompositeTransmission(ID3D11Texture2D* a_scene, ID3D11UnorderedAccessView* a_color, ID3D11UnorderedAccessView* a_motion,
		ID3D11ShaderResourceView* a_opaqueDepth);
	/** @brief Draws again, into its atlas, the body that a draw call has just drawn. */
	void ReplayIntoAtlas(UINT a_indexCount, UINT a_startIndex, INT a_baseVertex);
	/** @brief Whether the shape is another mod's fluid that this feature is set to hide. */
	bool IsHidden(const RE::BSLightingShaderProperty* a_property, const RE::BSGeometry* a_geometry) const;

	struct Settings
	{
		bool Enabled = true;
		bool ReconstructSkin = true;
		bool Emit = true;
		float Amount = 1.0f;
		float JetAmount = 0.5f;
		float Milkiness = 0.4f;
		float Gloss = 0.85f;
		float Relief = 1.0f;
		bool HideOtherFluids = false;
		bool LandAnywhere = true;
		float Viscosity = 1.0f;
		float Cohesion = 1.0f;
		float SkinAdhesion = 1.0f;
		float SurfaceAdhesion = 1.0f;
	} settings;

	/// Mirrored by SharedData::BodyFluidsSettings.
	struct alignas(16) CommonBufferData
	{
		float Density;
		float Roughness;
		float Relief;
		float TexelSize;
	};
	STATIC_ASSERT_ALIGNAS_16(CommonBufferData);

	/** @brief The settings in the form the lighting shader reads. */
	CommonBufferData GetCommonBufferData() const;

	struct Hooks;

private:
	// Fluid added to a film: a dome of the given height, round or drawn out along an axis
	struct Splat
	{
		float2 center;  // on the body texture
		float2 axis;    // unit direction the splat is drawn out along
		float radius;   // across the axis, as a share of the texture
		float stretch;  // length along the axis over the width across it
		float height;   // at the centre, game units
		uint32_t fluid;
		float seed;  // tells one splat's unevenness from another's
		float unevenness = 1.0f;
		bool merge = false;
		float taper = 0.0f;
		uint32_t profile = 0;
	};

	struct Film
	{
		uint32_t id = 0;
		RE::FormID actor = 0;
		uint32_t part = 0;  // a SkinSurfaces::Part
		// The part's diffuse texture: shapes of the actor that show it share its layout, so they share the film
		RE::NiPointer<RE::NiSourceTexture> skin;
		uint32_t skinVertices = 0;  // in the part's main shape, which shows it
		// A part may hold small shapes with textures of their own; the part's is that of the largest shape
		// drawn in the frame, which becomes the skin when the next frame starts
		RE::NiPointer<RE::NiSourceTexture> largestSkin;
		uint32_t largestVertices = 0;
		std::unique_ptr<Texture2D> height;  // made when fluid is first laid
		std::unique_ptr<Texture2D> kind;    // top fluid index and residual jet film bit
		std::vector<Splat> pending;
		bool wet = false;  // fluid has been laid in it

		// Camera-relative position of each point of the texture, now and a frame ago; see Atlas.hlsli
		std::unique_ptr<Texture2D> atlas;
		std::unique_ptr<Texture2D> atlasPrevious;
		float3 atlasCamera{};        // camera position the atlas was drawn from
		float3 previousAtlasCamera{};
		float atlasInterval = 0.0f;
		uint atlasFrame = UINT_MAX;  // frame it was last drawn in
		uint unseen = UINT_MAX;      // frames of the strands' since it last was
		bool atlasWanted = false;
		float unwanted = 0;  // seconds since it last was
		uint strandFrame = UINT_MAX;  // frame the strands on this body were last drawn in

		/** @brief Its atlas says where the body is now, or was a frame ago. */
		bool Shown() const { return atlas && unseen <= 2; }
	};

	// Where a point's flight ends
	struct Spot
	{
		float time;  // on the strands' clock
		uint32_t film;  // 0 where it is not skin
		float2 uv;
		float toTexture;  // share of the texture a game unit spans there
		float3 position;  // world, when it was worked out
		float3 normal;
		RE::FormID wearer = 0;  // the character it is on, where it is not skin; 0 for the world
		bool swept = false;
	};

	// A bit of a strand
	struct Point
	{
		uint32_t serial = 0;
		uint32_t fluid = 0;
		float3 position;  // world; where it landed, once it has
		float3 velocity;
		float radius = 0;      // of the strand there, unstretched, game units
		float jetSpan = 0;     // emitted length, converted to unit length on landing
		float impactRadius = 0;
		float impactLoad = 0;  // fresh fraction of the contact area on skin, pooled mass on ground
		float rupture = 0;  // free jet link stretch limit
		float rest = 0;        // how far the next point was when that one left the tip; 0 until it has
		float along = 0;       // how far along the strand it left the tip, game units
		float age = 0;         // seconds in the air
		bool torn = false;     // the strand has parted between this point and the next
		bool hangs = false;    // in the air and held up by the strand: one of a thread that hangs from skin
		bool pendant = false;  // a skin-fed jet tip, including its retracting tail after release
		float3 bendFromTip{};  // position of the free midpoint relative to the hanging tip
		float3 bendVelocity{};
		bool sharedFeed = false;  // only the original donor advances the neck
		float hold = 0;        // of a thread: how long the stretch to the next point can be before it pulls, game units
		float bridgeSpan = 0;  // initial length suspended between two fresh skin contacts
		float skinDraw = -1.0f;  // outgoing wet link, negative until both endpoints share a verified patch
		float back = 0;        // of a thread: seconds that stretch still springs back for, since the thread parted
		uint32_t feeds = 0;    // the drop that is letting go of it, which fills from it
		uint32_t film = 0;     // the film of the skin it lies on; 0 in the air
		float2 uv;
		std::optional<Spot> spot;  // where its flight ends, as last worked out
		std::optional<float3> sweepStart;
		float sweepTime = 0.0f;

		// Of a point on skin
		float toTexture = 0;    // share of the texture a game unit spans there
		float lain = 0;         // seconds it has lain
		float spread = 1;       // how many times its first width it has spread to
		float trail = 0;        // how far it has run since it last left fluid behind, game units
		float trailMass = 0;    // fluid waiting to be deposited into the film
		float2 trailUV{};       // where the last trail stamp ended
		float tail = 0;         // how far behind it what it drags reaches as it runs, game units
		float3 tailAxis{};      // direction from the last attachment to the loose tip
		float edge = 0;         // seconds since it ran off the edge of its skin, while the skin beyond is looked for; 0 on skin
		bool surveyed = false;  // how the skin lies under it is known
		float placed = 0;       // the clock when where it is was last read from the skin
		float3 carried;         // how the skin under it was moving then, game units per second
		float3 carrierAcceleration;
		float releaseTime = 0.0f;
		float grip = 0.0f;
		float dripReserve = 0.0f;
		float neck = 0.0f;  // peak strain in flight or accumulated draw on a drip's root
		float3 normal;          // of the skin, out of the body
		float3 downhill;        // the way down along the skin
		float3 alongU, alongV;  // surface derivatives per unit UV
		float3 normalU, normalV;
		float3 rimSlope{};  // extra downhill slope under the outer part of a bead
		float2 slide;           // tangent velocity in texture units per second
		float2 runAxis{};       // recent direction of travel in UV per game unit

		// Of a point lying on something that is not skin: the world, or what a character wears
		bool grounded = false;
		RE::FormID wearer = 0;                // the character whose bone carries it; 0 for the world
		RE::NiPointer<RE::NiAVObject> bone;   // that bone
		const RE::NiAVObject* body = nullptr; // that character's 3D when it landed; only ever compared
		RE::NiPoint3 local;                   // where it lies in the bone's space
		RE::NiPoint3 localNormal;
		uint32_t place = 0;                   // the interior cell or worldspace what lies in the world is in

		/** @brief Jet volume divided by pi, or the area weight for a pool or burst. */
		float Mass() const { return radius * radius * (jetSpan > 0.0f ? jetSpan : 1.0f); }

		void DrawTail(const float3& anchor, float limit)
		{
			tailAxis = position - anchor;
			tail = std::min(tailAxis.Length(), limit);
			tailAxis.Normalize();
		}
	};

	struct Strand
	{
		uint32_t id = 0;
		float seed = 0;             // tells its unevenness from another's
		CSBodyFluidsEmitter emitter = 0;  // that let it out; 0 for what came off skin
		bool jet = false;
		std::vector<Point> points;  // first out first
	};

	// Something that lets fluid out
	struct Emitter : BodyFluidsClients::Start
	{
		uint32_t state = CS_BODY_FLUIDS_RUNNING;
		size_t released = 0;  // pulses that are over, or drops thrown
		float volume = 0;     // let out so far, as squared radius times length
		float clock = 0;
		uint32_t jetTick = 0;
		float sinceEmit = 0;
		uint32_t within = 0;  // the interior cell or worldspace it was placed in
		float prepareIn = 0;  // seconds until the bodies near it are looked for again
		uint32_t strand = 0;  // being fed by the pulse in progress, or the pool; 0 for none
		float gathered = 0;   // of a pool, as a volume
		float pourAt = 0;     // gathered, it pours out at this much
		float pourTo = -1;    // pouring, until this little is left; below 0 while it gathers
		float tipRadius = 0;  // drawn at the tip: the pool; 0 to draw the strand's last width there
		float3 tip;           // this frame
		float3 direction;
		float3 previousTip, previousDirection;
		float3 jetHeading;  // sampled once when the current strand leaves the tip
		float3 tipVelocity;
		bool tipKnown = false;

		bool Done() const { return state != CS_BODY_FLUIDS_RUNNING; }
		/** @brief Where the tip was a share of the way through the frame. */
		float3 NozzleAt(float a_share) const { return previousTip + (tip - previousTip) * a_share; }
		/** @brief Which way it pointed then. */
		float3 HeadingAt(float a_share) const
		{
			const float3 heading = previousDirection + (direction - previousDirection) * a_share;
			return heading.LengthSquared() > 1e-4f ? heading / heading.Length() : direction;
		}
	};

	// How a fluid behaves, with the settings worked in
	struct Medium
	{
		float viscosity;
		float cohesion;
		float skinAdhesion;
		float surfaceAdhesion;
	};

	/// Mirrored by BodyFluids.hlsli.
	struct FluidLook
	{
		float3 pigment;
		float density;
		float roughness;
		float opacity;
		float lift;  // 1 where it only lightens what it lies on
		float pad;
	};
	static_assert(sizeof(FluidLook) == 32);

	/// Mirrored by Strand.hlsli.
	struct StrandPoint
	{
		float3 position;
		float radius;
		float2 uv;
		uint32_t film;
		uint32_t flags;
		float3 motion;
		float spread;
		float along;
		float seed;
		float reach;
		float3 normal;  // of what it lies on, where that is not skin
		float2 skinRun;  // the downhill direction and extension of a running bead, in skin UVs
	};
	static_assert(sizeof(StrandPoint) == 80);

	/// Mirrored by Strand.hlsli.
	struct alignas(16) StrandBufferData
	{
		float3 PreviousShift;
		uint SegmentOffset;
		float4 Screen;  // x: half the height of what is drawn to, pixels
		float4 AtlasShift[16];  // XYZ is the camera offset, W marks an atlas drawn this frame
	};
	STATIC_ASSERT_ALIGNAS_16(StrandBufferData);

	/// Mirrored by Land.cs.hlsl.
	struct Flight
	{
		float3 position;
		float fall;  // 1 where it falls freely, 0 where its path is straight
		float3 velocity;
		float radius;  // how near a point of the skin its path must come to land there; 0 for the usual
		// Skin it does not land on: that of film `avoid >> 20` within avoidTexels of texel `avoid & 0xFFFFF`
		uint32_t avoid = UINT32_MAX;
		float avoidTexels = 0;
		uint32_t skip = 0;  // films it does not land on, a bit for each
		float pad = 0;
		float3 previous;
		float rewind = 0.0f;
	};
	static_assert(sizeof(Flight) == 64);

	/// Mirrored by Land.cs.hlsl.
	struct Landing
	{
		uint32_t entry;  // when and where the path first goes in through skin, packed; all bits set for nowhere
		uint32_t exit;   // and where it first comes out through it
		float position[3];
		float alongU[3];  // change of position across the texture, game units per texture width
		float alongV[3];
		float uv[2];
		float normal[3];  // none where the texture covers no skin
		// What else the path meets, in the frame's depth
		float groundTime;  // seconds along the path, or the contact radius for a skin survey
		uint32_t ground;   // kGroundMet, kGroundClear
		float groundPosition[3];  // normal derivative along U for skin surveys
		float groundNormal[3];    // normal derivative along V for skin surveys
		uint32_t owner;  // the character whose pixel it is, by its number in the cast from 1; 0 for none
		float surfaceVelocity[3];  // surveys only, measured at the same UV in both atlases
		uint32_t hasSurfaceVelocity;
		float rimSlope[3];  // surveys only
	};
	static_assert(sizeof(Landing) == 128);

	/// Mirrored by Land.cs.hlsl.
	struct alignas(16) LandBufferData
	{
		float3 BoundsMin;
		uint Count;
		float3 BoundsMax;
		float Horizon;
		float3 Gravity;
		float Radius;
		float3 Shift;
		uint Film;
		float3 PreviousShift;
		float SampleSeconds;
	};
	STATIC_ASSERT_ALIGNAS_16(LandBufferData);

	/// Mirrored by Land.cs.hlsl.
	struct alignas(16) GroundBufferData
	{
		float4x4 ViewProj;  // laid out as the per-frame buffer's
		float4x4 ViewProjInverse;
		float2 ScreenScale;
		uint Count;
		float Horizon;
		float3 Gravity;
		float Thickness;
	};
	STATIC_ASSERT_ALIGNAS_16(GroundBufferData);

	// Flights sent to the GPU whose landings are on their way back
	struct Cast
	{
		float clock;                    // when they were gathered
		std::vector<uint32_t> serials;  // of the point each flight is
		std::vector<float> rewinds;     // how long before then each flight was cast from, seconds
		std::vector<uint32_t> surveys;  // of the point on skin each survey is of
		std::vector<uint32_t> films;    // the film each film number stood for
		std::vector<float3> cameras;    // and the camera its atlas was drawn from
		std::vector<bool> probes;  // for each flight: a look at what a point already lies on
		float3 camera;             // the flights' positions are relative to it
		std::vector<RE::FormID> owners;  // the characters the mask numbered
	};

	/// Mirrored by Splat.cs.hlsl.
	struct alignas(16) SplatBufferData
	{
		float2 Center;
		float2 Axis;
		float Radius;
		float Stretch;
		float Height;
		uint Size;
		int Origin[2];
		float Seed;
		float Unevenness;
		uint Merge;
		float Taper;
		uint Profile;
		uint Fluid;
	};
	STATIC_ASSERT_ALIGNAS_16(SplatBufferData);
	static_assert(sizeof(SplatBufferData) == 64);

	// Segments of the strands to draw with one body: where they start in the list, and how many
	struct Batch
	{
		uint32_t offset = 0;
		uint32_t count = 0;
		uint32_t replaced = 0;
		uint32_t tileOffset = 0;
		uint32_t tileCount = 0;
	};

	// A shader being compiled on another thread, or compiled
	struct Shader
	{
		std::future<ID3D11DeviceChild*> compiling;
		winrt::com_ptr<ID3D11DeviceChild> made;
		bool started = false;
		/** @brief It was compiled and came to nothing. */
		bool Failed() const { return started && !compiling.valid() && !made; }
	};
	using ShaderMap = std::map<uint32_t, Shader>;
	using Defines = std::vector<std::pair<const char*, const char*>>;

	/** @brief The film of a part of the actor, made if it has none. With a_evict, a full list makes room by dropping a film. */
	Film* GetFilm(RE::Actor* a_actor, uint32_t a_part, bool a_evict);
	Film* FindFilm(uint32_t a_id);
	Film* FindFilm(RE::FormID a_actor, uint32_t a_part);
	/** @brief The film a skin draw shows, or null; whether the draw is of that part's main shape. */
	Film* FindFilm(const RE::BSRenderPass* a_pass, bool& o_main);
	/** @brief Makes a map of a film for the splat shader to write, all zeros. */
	static std::unique_ptr<Texture2D> MakeMap(DXGI_FORMAT a_format, const char* a_name);
	/**
	 * @brief The shader in a slot, once it is made. The first call starts compiling it on another thread;
	 * until that is done, and if it fails, this gives null. Nothing waits for a compile.
	 * @param a_defines Called once, when the compile starts, for its defines.
	 */
	ID3D11DeviceChild* Compile(Shader& a_slot, const wchar_t* a_path, const char* a_profile, const char* a_entry, const char* a_name, const std::function<Defines()>& a_defines = {});
	/** @brief Lighting, compiled for a descriptor with one more define. */
	ID3D11DeviceChild* CompileVariant(ShaderMap& a_shaders, const RE::BSShader& a_shader, uint32_t a_descriptor, const char* a_define, const char* a_profile, const char* a_entry, const char* a_name);
	ID3D11ComputeShader* SplatShader();
	ID3D11ComputeShader* LandShader();
	ID3D11ComputeShader* ProbeShader();
	ID3D11ComputeShader* GroundShader();
	ID3D11PixelShader* AtlasPixelShader();
	ID3D11PixelShader* OwnerPixelShader();

	/** @brief Starts what a client asked to start. */
	void StartEmitter(const BodyFluidsClients::Start& a_start);
	/** @brief Ends the emitters on a character, or all of them for 0, before they are done. */
	void EndEmitters(RE::FormID a_actor);
	/** @brief Removes the fluid on a character and the emitters on it; 0 for all there is. */
	void ClearFluid(RE::FormID a_actor);
	/** @brief Takes points out of their strands, which part there. */
	void RemovePoints(const std::function<bool(const Point&)>& a_gone);
	/**
	 * @brief Gives the bodies near a place films: skin needs one to be landed on, its atlas is how the landing is found.
	 * @param a_evict Makes room for the player and for a_actor, where there is one, by dropping the films of others.
	 */
	void PrepareBodies(const RE::Actor* a_actor, const float3& a_place, bool a_evict);
	/** @brief Finds where each emitter's tip is this frame, reports on each, and drops those that are done. */
	void UpdateEmitters(float a_delta);
	/** @brief Writes how each fluid looks to the buffer the pixel shader reads. */
	void UploadFluids();
	/** @brief Binds what the pixel shader needs to tell fluids apart: the film's map of them, if it has one, and how each looks. */
	void BindFluids(const Film* a_film) const;
	/** @brief How a fluid behaves. */
	Medium MediumOf(uint32_t a_fluid) const;
	/** @brief Moves what a body holds along with it, where the body was put somewhere faster than it can move. */
	void UpdateBodies(float a_delta);
	/** @brief Lets an emitter out for a step. */
	void Emit(Emitter& a_emitter, float a_step, float a_frameShare);
	/** @brief Adds a point to the strand that the pulse in progress feeds. */
	void Jet(Emitter& a_jet, float a_step, float a_frameShare);
	/** @brief Gathers fluid in a pool. Once enough has, it oozes out as a thread that hangs from the pool, and lets go of it once out. */
	void Pour(Emitter& a_pool, float a_step);
	/** @brief Throws the drops of a burst that are due. */
	void Throw(Emitter& a_burst, float a_frameShare);
	/** @brief How much fluid a point stands for, as squared radius times length. */
	static float Volume(const Point& a_point);
	/** @brief Where there are too many points, drops the oldest strand that is no longer fed, or else the oldest point. */
	void MakeRoom();
	/** @brief Starts a strand the emitter feeds, empty until it lets something out. */
	Strand& NewStrand(Emitter& a_emitter);
	/** @brief Moves the strands on by one step. */
	void Step(float a_step, float a_frameShare);
	/** @brief Lays a point down where its flight ended: on skin, with its fluid into that body's film; anywhere else, in the space of what carries it. */
	void Land(std::vector<Point>& a_points, size_t a_point);
	/** @brief Transfers a shallow deposit to the skin height map once it is no longer holding a strand in the air. */
	bool BakeFilm(Strand& a_strand, size_t a_point, bool a_fed);
	/** @brief Moves what lies on what characters wear with their bones, and drops what lies in a place the player has left. */
	void UpdateGround(float a_delta);
	/** @brief Takes what a look at a point lying on something that is not skin found: the surface it lies on, nothing there, or nothing seen. */
	void ReadProbe(Point& a_point, const Landing& a_found);
	/** @brief Whether a point lies on something: skin or anything else. */
	static bool Lies(const Point& a_point) { return a_point.film || a_point.grounded; }
	/** @brief Takes how a point lies from the normal of what it lies on, where that is not skin. */
	static void Lie(Point& a_point, const float3& a_normal);
	/** @brief Moves a point lying on skin on by one step: it spreads and runs down the skin. */
	void Creep(Point& a_point, float a_step, bool a_anchor);
	/** @brief Lets a point go from the skin it lies on. */
	void Detach(Point& a_point);
	/**
	 * @brief Lays a point that ran off the edge of its skin onto the skin found beyond it, with its trail joined up at that edge.
	 * @param a_camera Camera position the found skin's atlas was drawn from.
	 * @param a_read The clock when the skin was found there.
	 */
	void Cross(Point& a_point, Film& a_film, const Landing& a_found, const float3& a_camera, float a_read);
	/** @brief Takes how the skin lies at a point from what was read of it there. */
	static void ReadSkin(Point& a_point, const Landing& a_found);
	/** @brief Share of the texture a game unit spans where a landing was read. */
	static float ToTexture(const Landing& a_found);
	/** @brief Starts a drop under a point: it hangs by a stem from where the point lies, and fills from it. */
	void Drip(Point& a_point);
	static bool SharesRim(const Point& a_donor, const Point& a_root);
	static float PendantRadius(const Point& a_root, const Point& a_tip);
	/** @brief Gives the drop a point is letting go of a step's worth of what the point holds. */
	void Feed(Point& a_point, float a_step);
	/** @brief Finds a point by its serial, and the strand's points it is among. Null where it is gone. */
	Point* Locate(uint32_t a_serial, std::vector<Point>*& o_points);
	/** @brief Where a point is now: one on skin has gone on with the skin since it was last found. */
	float3 Place(const Point& a_point) const;
	/** @brief How a point moves: one on skin, as the skin under it does. */
	static float3 Speed(const Point& a_point);
	/** @brief Whether two points lie on the same skin with no seam of its texture between them. */
	static bool Joined(const Point& a_point, const Point& a_other);
	/** @brief How far apart two points of a strand are, game units. */
	static float Apart(const Point& a_point, const Point& a_other);
	/** @brief How far apart a point and the next along the strand may come before the strand parts between them. */
	static float Reach(const Point& a_point, const Point& a_next);
	/** @brief Parts a strand between a point and the next, or, where that stretch is in the air with skin at an end of it, makes a thread of it. */
	void Part(Strand& a_strand, size_t a_point);
	/**
	 * @brief Makes a thread of the stretch between a point and the next: a row of points that hang from the skin at its ends.
	 * @param a_from Share of the way along it the thread starts at. Past 0, the strand parts there and the thread hangs from the far end.
	 * @param a_to Share of the way it ends at. Short of 1, the strand parts there and the thread hangs from the near end.
	 */
	void Hang(Strand& a_strand, size_t a_point, float a_from, float a_to);
	/** @brief Parts a thread between a point and the next. What is left of it springs back. */
	void Snap(Strand& a_strand, size_t a_point);
	/** @brief Gives a stretch of thread that has grown long one more point, in the middle. */
	void Halve(Strand& a_strand, size_t a_point);
	/**
	 * @brief Looks after a strand's threads for a step: each draws out where skin holds it, and is fluid in flight where none does.
	 * @param a_pooled The strand's last point hangs from the pool that feeds it.
	 */
	void Tend(Strand& a_strand, float a_step, bool a_pooled);
	/** @brief The pool a strand oozes out of, while it does; null for any other strand. */
	const Emitter* Pool(const Strand& a_strand) const;
	/** @brief How many points all the strands have. */
	size_t PointCount() const;
	/** @brief Sends the points in flight to the GPU, to find where each lands, and points on skin, to find how the skin lies under each. */
	void CastFlights();
	/** @brief Takes the answers to what was last sent, once they are back. A point found under skin that faces down drips. */
	void ReadLandings();
	/** @brief Lists the strands' points and segments for the vertex shader. */
	void UploadStrands();
	/**
	 * @brief Draws, with the shaders of the body's draw, the strands that body carries, and those that lie on no
	 * skin, the first time any body is drawn in a frame.
	 * @param a_film The film whose strands are drawn; SIZE_MAX for none of a film's.
	 */
	void DrawStrands(size_t a_film);
	ID3D11ComputeShader* TransmissionShader();
	bool PrepareTransmission(const D3D11_VIEWPORT& a_viewport, bool a_reversed);
	/** @brief Keeps the shaders of the draw just made, for the atlas and for the strands drawn when the shape's draw ends. */
	void TakeHost();
	/** @brief Draws a character's shape, that a draw call has just drawn, again into the mask of whose pixels are whose. */
	void ReplayOwner(UINT a_indexCount, UINT a_startIndex, INT a_baseVertex);
	/** @brief Makes, or makes again at the size of the depth buffer, the mask of whose pixels are whose. */
	void EnsureOwners();

	/** @brief Lays some fluid on the actor's body at a fixed place on its texture. */
	void PlaceTest(RE::Actor* a_actor);
	/**
	 * @brief Lays what a strand leaves where it hits: a pool smeared along its heading, spatter, the strand and a run down the body.
	 * @param a_down Direction down the body there, radians on the texture; none where the skin faces up or down.
	 * @param a_toTexture Share of the texture a game unit spans there.
	 */
	void LaySplash(std::vector<Splat>& a_pending, float2 a_center, float a_heading, std::optional<float> a_down, float a_toTexture);
	/**
	 * @brief Lays a strand of fluid along a wandering path, thickening and thinning, with a lump at its end.
	 * @param a_start Where the strand begins, on the body texture.
	 * @param a_heading Direction it sets off in, radians on the body texture.
	 * @param a_length Along the path, game units.
	 * @param a_radius Half its width, game units.
	 * @param a_height Its thickness, game units.
	 */
	void LayStrand(std::vector<Splat>& a_pending, float2 a_start, float a_heading, float a_length, float a_radius, float a_height, float a_toTexture);
	/**
	 * @brief Leaves a splat of a running point's trail in a film, drawn out along the way the point runs.
	 * @param a_center On the film's texture.
	 * @param a_length How far along that way it reaches, game units; never less than a trail's splat does.
	 */
	void LayTrail(Film& a_film, Point& a_point);
	void Deposit(Film& a_film, const Point& a_point, float2 a_center, float2 a_axis, float a_radius, float a_stretch, float a_mass);
	void WetLink(Point& a_first, Point& a_second);
	static void UpdateCarrier(Point& a_point, const float3& a_velocity, float a_delta);
	bool MergeAdjacent(Point& a_first, Point& a_second);
	/** @brief Adds a round splat and, with a_halo, the thin watery film that spreads round it. Radius as a share of the texture. */
	void AddSplat(std::vector<Splat>& a_pending, float2 a_center, float a_radius, float a_height);
	float Random(float a_min, float a_max);

	std::vector<Film> films;
	Shader splatShader;
	std::unique_ptr<ConstantBuffer> splatBuffer;

	// Strands
	std::vector<Strand> strands;
	std::vector<Emitter> emitters;
	std::unordered_map<RE::FormID, float3> bodies;  // where each body with a film was last frame
	BodyFluidsClients::Fluids fluids;                // by number
	uint32_t fluidRevision = 0;
	std::unique_ptr<StructuredBuffer> fluidLooks;
	float clock = 0;                   // seconds the strands have been moved on by
	double stepDebt = 0;               // time not yet made up for by whole steps
	float frameDelta = 0;              // seconds this frame moved them on by
	uint32_t serial = 0;
	bool broken = false;  // the device refused a buffer the strands need
	float3 camera{};          // this frame's and last frame's
	float3 previousCamera{};

	// Atlas drawing
	size_t replaying = SIZE_MAX;  // film whose shape is between its geometry setup and restore, while its atlas is drawn
	size_t hosting = SIZE_MAX;    // film whose strands are drawn when that shape's draw ends
	const RE::BSShader* hostShader = nullptr;
	uint32_t hostDescriptor = 0;
	uint32_t hostPixelDescriptor = 0;
	ShaderMap atlasShaders;  // by vertex descriptor
	ShaderMap strandShaders;
	ShaderMap strandPixelShaders;  // by pixel descriptor
	ShaderMap strandOpticalShaders;
	// Compiles still running when the shaders were cleared: let finish on their own threads, never waited for on
	// the render thread, and what they make is dropped
	std::vector<std::future<ID3D11DeviceChild*>> retired;
	Shader atlasPixelShader;
	winrt::com_ptr<ID3D11ShaderResourceView> materialView;
	std::atomic_int compiles = 0;  // under way

	// Whose pixels are whose: the characters near emitters, numbered from 1 in the order of ownerActors, drawn
	// over the frame they were listed for; read by the next cast with that list
	Shader ownerPixelShader;
	std::unique_ptr<Texture2D> owners;
	winrt::com_ptr<ID3D11BlendState> ownerBlend;
	winrt::com_ptr<ID3D11DepthStencilState> ownerDepthState;
	std::vector<RE::FormID> ownerActors;
	bool ownersWanted = false;
	uint32_t owning = 0;  // number of the character whose shape is between its geometry setup and restore; 0 for none
	bool airHost = false;  // the shape being drawn takes the strands that lie on no skin
	winrt::com_ptr<ID3D11RasterizerState> rasterizer;
	// For each depth state a body is drawn with, the one its strands are drawn with
	std::array<winrt::com_ptr<ID3D11DepthStencilState>, 2> strandDepthStates;
	winrt::com_ptr<ID3D11Buffer> strandIndices;

	// Strand drawing
	std::unique_ptr<StructuredBuffer> strandPoints;
	std::unique_ptr<StructuredBuffer> strandSegments;
	std::unique_ptr<ConstantBuffer> strandBuffer;
	std::vector<StrandPoint> pointScratch;
	std::vector<uint32_t> segmentScratch;
	std::vector<Batch> batches;        // the strands in the air, then those on each film's body
	uint airborneFrame = UINT_MAX;     // frame the strands in the air were last drawn in

	struct TransmissionTargets
	{
		std::unique_ptr<Texture2D> radiance;
		std::unique_ptr<Texture2D> rayMotion;
		std::unique_ptr<Texture2D> depth;
		std::unique_ptr<Texture2D> sceneCopy;
		std::unique_ptr<ConstantBuffer> constants;
		winrt::com_ptr<ID3D11ComputeShader> resolve;
		ID3D11Texture2D* scene = nullptr;
		uint32_t frame = UINT_MAX;
		std::array<uint32_t, 2> viewport{};
		bool reversed = false;
	};
	TransmissionTargets transmission;
	Shader transmissionResolve;
	Shader surfaceShader;
	std::unique_ptr<StructuredBuffer> surfaceVertices;
	uint32_t surfaceCapacity = 0;

	// Landing
	Shader landShader;
	Shader probeShader;
	Shader groundShader;
	std::unique_ptr<ConstantBuffer> groundBuffer;
	size_t probeTurn = 0;  // where among the points lying on anything else the next look starts
	std::unique_ptr<StructuredBuffer> flightBuffer;
	std::unique_ptr<ConstantBuffer> landBuffer;
	winrt::com_ptr<ID3D11Buffer> landings;
	winrt::com_ptr<ID3D11UnorderedAccessView> landingsView;
	winrt::com_ptr<ID3D11Buffer> landingsReadback;
	std::vector<Flight> flightScratch;
	// A strand's points and threads as the solver takes them
	std::vector<Particles::Particle> particleScratch;
	std::vector<Particles::Link> linkScratch;
	std::optional<Cast> cast;
	size_t surveyTurn = 0;  // where among the points on skin the next survey starts

	float2 testPosition{ 0.42f, 0.56f };
	bool debugFilmOnly = false;
	enum class DebugView : uint32_t
	{
		Final,
		Particles,
		Geometry,
		RawDepth,
		SurfaceDepth,
		Thickness,
		Normal,
		Roughness,
		Specular,
		Transmission,
		Intersection,
		Count
	};
	DebugView debugView = DebugView::Final;
	std::mt19937 random{ std::random_device{}() };
	std::string status;

	// For the debug section and the log
	uint frame = UINT_MAX;
	uint32_t drawn = 0;  // draws that showed a film in the frame being drawn, and in the one before it
	uint32_t drawnLastFrame = 0;
	uint32_t strandDraws = 0;
	uint32_t strandDrawsLastFrame = 0;
	uint32_t emitted = 0;  // points, since the tally was last logged
	uint32_t landed = 0;
	uint32_t landedElsewhere = 0;
	uint32_t absorbed = 0;
	uint32_t missed = 0;
	uint32_t tallyDraws = 0;  // strand draws
};
