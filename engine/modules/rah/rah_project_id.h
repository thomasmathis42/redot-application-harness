/**************************************************************************/
/*  Redot Application Harness (RAH). MIT License. See LICENSE.            */
/**************************************************************************/
#pragma once

#include <string>

// Shared with the standalone launcher. The caller supplies platform Unicode casing
// and SHA-256, so this header has no engine or operating-system dependency.
class RAHProjectId {
	friend struct RAHProjectIdTestAccess;
	template <typename Char, typename Lower>
	static std::basic_string<Char> _normalize(std::basic_string<Char> p_path, bool p_windows, Lower p_lower) {
		for (Char &character : p_path) {
			if (character == Char('\\')) {
				character = Char('/');
			}
		}
		while (!p_path.empty() && p_path.back() == Char('/')) {
			p_path.pop_back();
		}
		return p_windows ? p_lower(p_path) : p_path;
	}

public:
	template <typename Char, typename Lower, typename Hash>
	static std::string compute(std::basic_string<Char> p_path, bool p_windows, Lower p_lower, Hash p_hash) {
		return p_hash(_normalize(p_path, p_windows, p_lower)).substr(0, 16);
	}
};
