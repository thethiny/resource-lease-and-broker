#include "Version.h"
#include <cctype>
#include <sstream>

std::optional<VersionNumber> ParseVersion(const std::string& text)
{
	size_t i = (!text.empty() && (text[0] == 'v' || text[0] == 'V')) ? 1 : 0;
	VersionNumber number{ 0, 0, 0 };
	int parts = 0;
	while (parts < 3)
	{
		if (i >= text.size() || text[i] < '0' || text[i] > '9')
			return std::nullopt;
		long value = 0;
		while (i < text.size() && text[i] >= '0' && text[i] <= '9')
		{
			value = value * 10 + (text[i] - '0');
			if (value > 1000000)
				return std::nullopt;
			i++;
		}
		number[parts++] = (int)value;
		if (i == text.size())
			break;
		if (text[i] != '.' || parts == 3)
			return std::nullopt;
		i++;
	}
	if (parts < 2 || i != text.size())
		return std::nullopt;
	return number;
}

std::optional<VersionNumber> ParseBuildVersion(const std::string& text, bool& preRelease)
{
	size_t dash = text.find('-');
	preRelease = dash != std::string::npos;
	if (!preRelease)
		return ParseVersion(text);
	std::string suffix = text.substr(dash + 1);
	if (suffix.empty())
		return std::nullopt;
	for (char c : suffix)
		if (!isalnum((unsigned char)c) && c != '.' && c != '-')
			return std::nullopt;
	return ParseVersion(text.substr(0, dash));
}

bool IsNewerVersion(const std::string& latest, const std::string& current)
{
	bool preRelease = false;
	auto a = ParseVersion(latest);
	auto b = ParseBuildVersion(current, preRelease);
	return a && b && (*a > *b || (*a == *b && preRelease));
}

bool IsDevVersion(const std::string& version)
{
	bool preRelease = false;
	auto number = ParseBuildVersion(version, preRelease);
	return !number || *number == VersionNumber{ 0, 0, 0 };
}

Json UpdatePrefs::Save() const
{
	Json json = Json::Object();
	json.Set("remindAt", remindAt);
	json.Set("checkedAt", checkedAt);
	json.Set("never", never);
	return json;
}

UpdatePrefs UpdatePrefs::Load(const Json& json)
{
	UpdatePrefs prefs;
	if (json["remindAt"].IsNumber())
		prefs.remindAt = json["remindAt"].AsInt();
	if (json["checkedAt"].IsNumber())
		prefs.checkedAt = json["checkedAt"].AsInt();
	if (json["never"].GetKind() == Json::Kind::Bool)
		prefs.never = json["never"].AsBool();
	return prefs;
}

std::string Sha256SumFor(const std::string& sums, const std::string& name)
{
	std::istringstream lines(sums);
	std::string line;
	while (std::getline(lines, line))
	{
		if (!line.empty() && line.back() == '\r')
			line.pop_back();
		if (line.size() < 66 || line[64] != ' ')
			continue;
		bool hex64 = true;
		for (size_t i = 0; i < 64; i++)
			hex64 = hex64 && isxdigit((unsigned char)line[i]);
		if (!hex64)
			continue;
		std::string file = line.substr(65);
		if (!file.empty() && (file[0] == ' ' || file[0] == '*'))
			file = file.substr(1);
		if (file == name)
		{
			std::string hex = line.substr(0, 64);
			for (char& c : hex)
				c = (char)tolower((unsigned char)c);
			return hex;
		}
	}
	return "";
}
