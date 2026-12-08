#pragma once

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

namespace Util
{
	/// One parse of an ini file that answers reads the way GetPrivateProfileStringA does: sections and
	/// keys match without regard to case, the first of a repeated section or key wins, and a value loses
	/// its surrounding whitespace and one pair of enclosing quotes.
	/// The API reopens and rescans the file on every call, so reading a whole file through it costs a
	/// file parse per key.
	class IniSnapshot
	{
	public:
		/// Returns nothing for content the API would decode differently (UTF-16, embedded NULs).
		static std::optional<IniSnapshot> Parse(std::string_view a_text)
		{
			if (a_text.find('\0') != std::string_view::npos)
				return std::nullopt;

			IniSnapshot snapshot;
			Section* section = nullptr;
			while (!a_text.empty()) {
				const auto lineEnd = a_text.find('\n');
				const auto line = Trim(a_text.substr(0, lineEnd));
				a_text.remove_prefix(lineEnd == std::string_view::npos ? a_text.size() : lineEnd + 1);

				if (line.empty() || line.front() == ';')
					continue;
				if (line.front() == '[') {
					// The name ends at the first ']', or at the end of the line when there is none.
					const auto name = Trim(line.substr(1, line.find(']') - 1));
					const auto [it, inserted] = snapshot.sections.try_emplace(Lower(name));
					// Keys of a repeated section are unreachable through the API.
					section = inserted ? &it->second : nullptr;
					continue;
				}
				const auto equals = line.find('=');
				if (!section || equals == std::string_view::npos)
					continue;
				section->try_emplace(Lower(Trim(line.substr(0, equals))), Unquote(Trim(line.substr(equals + 1))));
			}
			return snapshot;
		}

		/// The value of a key, or nullptr when the section or key is absent.
		const std::string* Find(std::string_view a_section, std::string_view a_key) const
		{
			const auto section = sections.find(Lower(a_section));
			if (section == sections.end())
				return nullptr;
			const auto key = section->second.find(Lower(Trim(a_key)));
			return key != section->second.end() ? &key->second : nullptr;
		}

	private:
		using Section = std::unordered_map<std::string, std::string>;

		static std::string_view Trim(std::string_view a_text)
		{
			constexpr std::string_view kSpace = " \t\r\n\v\f\x1a";
			const auto first = a_text.find_first_not_of(kSpace);
			if (first == std::string_view::npos)
				return {};
			return a_text.substr(first, a_text.find_last_not_of(kSpace) - first + 1);
		}

		static std::string_view Unquote(std::string_view a_value)
		{
			if (a_value.size() >= 2 && (a_value.front() == '"' || a_value.front() == '\'') && a_value.back() == a_value.front())
				return a_value.substr(1, a_value.size() - 2);
			return a_value;
		}

		static std::string Lower(std::string_view a_text)
		{
			std::string lower(a_text);
			std::ranges::transform(lower, lower.begin(), [](unsigned char c) { return static_cast<char>(c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : c); });
			return lower;
		}

		std::unordered_map<std::string, Section> sections;
	};
}
