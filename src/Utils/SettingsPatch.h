#pragma once

#include <nlohmann/json.hpp>
#include <string>
#include <vector>

using json = nlohmann::json;

struct Feature;

namespace Util::Settings
{
	/**
	 * @brief Builds the minimal user layer for values controlled by an override.
	 * @param a_current Current effective settings.
	 * @param a_override Mod-provided override settings.
	 * @return Changed values shaped like a_override; empty when they match.
	 */
	json BuildUserOverride(const json& a_current, const json& a_override);

	// Collects keys of a_incoming that a_known has no counterpart for, as dotted
	// paths, recursing into nested groups. The settings serializers drop keys they
	// don't recognize, so a mis-nested or misspelled key would otherwise apply
	// nothing while still reporting success.
	void CollectUnknownSettingKeys(const json& a_incoming, const json& a_known,
		const std::string& a_prefix, std::vector<std::string>& a_out);
}
