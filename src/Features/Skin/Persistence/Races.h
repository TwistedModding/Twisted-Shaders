#pragma once

#include "Characters.h"

// Skin adjustments for everyone of a race, a sex or both, kept as JSON files in
// Data/SKSE/Plugins/CommunityShaders/AdvancedSkin/Races. They follow the actor rather than the
// texture, so they keep applying when a distribution plugin such as OSkin NG hands every actor
// a different skin pack.
namespace SkinRaces
{
	inline constexpr const char* Format = "CommunityShaders.SkinRace";

	/// What the files are matched against.
	struct Identity
	{
		std::string race;  ///< Editor ID as the game spells it, such as "NordRace". Empty when there is no actor.
		bool female = false;
		bool operator==(const Identity&) const = default;
		explicit operator bool() const { return !race.empty(); }
	};
	Identity IdentityOf(RE::Actor* a_actor);

	struct File
	{
		std::vector<std::string> races;  ///< Lower-case editor IDs. Empty matches every race.
		std::optional<bool> female;      ///< Empty matches both sexes.
		SkinCharacters::Customization customization;
		std::filesystem::path file;
	};
	struct State
	{
		std::vector<File> files;                        ///< In the order they apply: sex only, race only, race and sex, then by file name.
		std::vector<SkinCharacters::Problem> problems;  ///< Files that were ignored, and why.
	};
	using Snapshot = std::shared_ptr<const State>;

	std::filesystem::path Directory();
	/// Reads every file again. Requires loaded game data.
	void Reload();
	Snapshot Get();
	bool Matches(const File& a_file, const Identity& a_identity);
	/// Everything the matching files set for one skin texture (material key), later files over earlier ones.
	SkinMaterials::Changes Resolve(const State& a_state, const Identity& a_identity, const std::string& a_key);
	/// Where a skin pack's texture would be without the pack: "textures/oskin/<pack>/x.dds" gives
	/// "textures/x.dds". Empty for any other key.
	std::string PackRelativeKey(const std::string& a_key);
	/// Writes adjustments as a file for one race and sex. Takes effect on the next `Reload`.
	void Export(const std::filesystem::path& a_path, const Identity& a_identity, SkinCharacters::Customization a_customization);
}
