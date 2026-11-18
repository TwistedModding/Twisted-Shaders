#include "Races.h"

#include "../Editor/Files.h"

#include <mutex>
#include <set>

namespace SkinRaces
{
	namespace
	{
		constexpr size_t MaxRaces = 256;

		std::mutex mutex;
		Snapshot state = std::make_shared<State>();

		const char* SexName(bool a_female)
		{
			return a_female ? "female" : "male";
		}
		std::string EditorID(const RE::TESRace* a_race)
		{
			const auto* id = a_race ? a_race->GetFormEditorID() : nullptr;
			return id ? id : "";
		}

		// One editor ID or a list of them.
		std::vector<std::string> ParseRaces(const json& a_value)
		{
			const auto invalid = [] {
				return std::runtime_error(T("feature.skin.race_file_race", "\"race\" must be a race editor ID such as \"NordRace\", or a list of at most 256 of them."));
			};
			std::vector<std::string> result;
			const auto add = [&](const json& a_item) {
				if (!a_item.is_string() || a_item.get_ref<const std::string&>().empty())
					throw invalid();
				result.push_back(SkinCharacters::Lower(a_item.get_ref<const std::string&>()));
			};
			if (a_value.is_array()) {
				if (a_value.empty() || a_value.size() > MaxRaces)
					throw invalid();
				for (const auto& item : a_value)
					add(item);
			} else {
				add(a_value);
			}
			return result;
		}
		bool ParseSex(const json& a_value)
		{
			const auto text = a_value.is_string() ? SkinCharacters::Lower(a_value.get_ref<const std::string&>()) : std::string();
			if (text != SexName(true) && text != SexName(false))
				throw std::runtime_error(T("feature.skin.race_file_sex", "\"sex\" must be \"female\" or \"male\"."));
			return text == SexName(true);
		}
		int Specificity(const File& a_file)
		{
			return (a_file.races.empty() ? 0 : 2) + (a_file.female ? 1 : 0);
		}
		const SkinMaterials::Changes* FindMaterial(const SkinCharacters::Customization& a_customization, const std::string& a_key)
		{
			auto found = a_customization.materials.find(a_key);
			if (found == a_customization.materials.end())
				if (const auto relative = PackRelativeKey(a_key); !relative.empty())
					found = a_customization.materials.find(relative);
			return found == a_customization.materials.end() ? nullptr : &found->second;
		}
	}

	Identity IdentityOf(RE::Actor* a_actor)
	{
		if (!a_actor)
			return {};
		const auto* npc = a_actor->GetActorBase();
		return { EditorID(a_actor->GetRace()), npc && npc->IsFemale() };
	}

	std::filesystem::path Directory()
	{
		return SkinCharacters::Directory().parent_path() / "Races";
	}

	void Reload()
	{
		std::set<std::string> installed;
		if (auto* data = RE::TESDataHandler::GetSingleton())
			for (const auto* race : data->GetFormArray<RE::TESRace>())
				installed.insert(SkinCharacters::Lower(EditorID(race)));
		State next;
		for (const auto& path : SkinCharacters::ListFiles(Directory(), next.problems)) {
			try {
				const auto value = SkinCharacters::ReadFile(path);
				File file;
				file.customization = SkinCharacters::DecodeCustomization(value, Format);
				if (value.contains("race"))
					file.races = ParseRaces(value.at("race"));
				if (value.contains("sex"))
					file.female = ParseSex(value.at("sex"));
				if (file.races.empty() && !file.female)
					throw std::runtime_error(T("feature.skin.race_file_no_condition", "The file needs \"race\", \"sex\" or both."));
				if (!file.races.empty() && std::none_of(file.races.begin(), file.races.end(), [&](const auto& race) { return installed.contains(race); }))
					throw std::runtime_error(T("feature.skin.race_file_races_missing", "Not used: none of its races exist in this game."));
				file.file = path;
				next.files.push_back(std::move(file));
			} catch (const std::exception& e) {
				next.problems.push_back({ path, e.what() });
			}
		}
		std::stable_sort(next.files.begin(), next.files.end(), [](const auto& a, const auto& b) { return Specificity(a) < Specificity(b); });
		for (const auto& problem : next.problems)
			logger::warn("[Advanced Skin] {}: {}", SkinEditor::UTF8(problem.file), problem.diagnostic);
		logger::info("[Advanced Skin] {} race and sex file(s) in use.", next.files.size());
		std::lock_guard lock(mutex);
		state = std::make_shared<State>(std::move(next));
	}

	Snapshot Get()
	{
		std::lock_guard lock(mutex);
		return state;
	}

	bool Matches(const File& a_file, const Identity& a_identity)
	{
		if (!a_identity || (a_file.female && *a_file.female != a_identity.female))
			return false;
		return a_file.races.empty() || std::ranges::find(a_file.races, SkinCharacters::Lower(a_identity.race)) != a_file.races.end();
	}

	SkinMaterials::Changes Resolve(const State& a_state, const Identity& a_identity, const std::string& a_key)
	{
		SkinMaterials::Changes result;
		for (const auto& file : a_state.files) {
			if (!Matches(file, a_identity))
				continue;
			result = SkinMaterials::Merge(std::move(result), file.customization.all);
			if (const auto* material = FindMaterial(file.customization, a_key))
				result = SkinMaterials::Merge(std::move(result), *material);
		}
		return result;
	}

	std::string PackRelativeKey(const std::string& a_key)
	{
		constexpr std::string_view packs = "textures/oskin/";
		if (!a_key.starts_with(packs))
			return {};
		const auto pack = a_key.find('/', packs.size());
		return pack == std::string::npos ? std::string() : "textures/" + a_key.substr(pack + 1);
	}

	void Export(const std::filesystem::path& a_path, const Identity& a_identity, SkinCharacters::Customization a_customization)
	{
		if (!a_identity)
			throw std::runtime_error(T("feature.skin.race_file_no_race", "This character's race has no editor ID to write a file for."));
		// A pack's texture is recorded by its usual path, so the file serves every pack given to the race.
		decltype(a_customization.materials) materials;
		for (auto& [key, changes] : a_customization.materials) {
			const auto relative = PackRelativeKey(key);
			materials.insert_or_assign(relative.empty() ? key : relative, std::move(changes));
		}
		a_customization.materials = std::move(materials);
		a_customization.name = std::format("{} {}", a_identity.race, SexName(a_identity.female));
		SkinCharacters::Normalize(a_customization);
		const auto text = SkinCharacters::EncodeCustomization(
			{ { "format", Format }, { "version", SkinCharacters::Version }, { "race", nlohmann::ordered_json::array({ a_identity.race }) }, { "sex", SexName(a_identity.female) } }, a_customization);
		const SkinEditor::Output output{ a_path, { text.begin(), text.end() } };
		SkinEditor::Publish(std::span(&output, 1), false);
	}
}
