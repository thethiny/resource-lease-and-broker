#include "Pattern.h"
#include <cctype>

bool GlobMatch(const std::string& pattern, const std::string& text)
{
	// Iterative match with one backtrack point per star
	size_t p = 0, t = 0, starP = std::string::npos, starT = 0;
	while (t < text.size())
	{
		if (p < pattern.size() && (pattern[p] == '?' || std::tolower((unsigned char)pattern[p]) == std::tolower((unsigned char)text[t])))
		{
			p++;
			t++;
		}
		else if (p < pattern.size() && pattern[p] == '*')
		{
			starP = p++;
			starT = t;
		}
		else if (starP != std::string::npos)
		{
			p = starP + 1;
			t = ++starT;
		}
		else
			return false;
	}
	while (p < pattern.size() && pattern[p] == '*')
		p++;
	return p == pattern.size();
}

bool MatchesAny(const std::vector<std::string>& patterns, const std::string& text)
{
	for (const std::string& pattern : patterns)
		if (GlobMatch(pattern, text))
			return true;
	return false;
}

std::string ProposePattern(const std::string& exeName)
{
	std::string name = exeName;
	if (name.size() > 4 && GlobMatch("*.exe", name))
		name.resize(name.size() - 4);
	size_t cut = name.find_first_of("-_. ");
	if (cut != std::string::npos && cut > 0)
		name.resize(cut);
	// Cut at the first lower-to-upper change: "MyGameClient" -> "MyGame"
	for (size_t i = 1; i < name.size(); i++)
	{
		if (std::islower((unsigned char)name[i - 1]) && std::isupper((unsigned char)name[i]) && i >= 3)
		{
			name.resize(i);
			break;
		}
	}
	return name + "*";
}
