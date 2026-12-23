#include "Format.h"
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>

std::string ToLower(std::string text)
{
	for (char& c : text)
		c = (char)std::tolower((unsigned char)c);
	return text;
}

std::optional<int64_t> ParseSize(const std::string& text)
{
	std::string value = ToLower(text);
	if (value.empty())
		return std::nullopt;
	const char* start = value.c_str();
	char* end = nullptr;
	double number = strtod(start, &end);
	if (end == start || number < 0 || !std::isfinite(number))
		return std::nullopt;
	std::string unit = end;
	double scale;
	if (unit.empty() || unit == "g" || unit == "gb")
		scale = (double)kGB;
	else if (unit == "m" || unit == "mb")
		scale = (double)kMB;
	else if (unit == "t" || unit == "tb")
		scale = (double)kGB * 1024;
	else
		return std::nullopt;
	return (int64_t)std::llround(number * scale);
}

std::optional<int64_t> ParseDuration(const std::string& text)
{
	std::string value = ToLower(text);
	if (value.empty())
		return std::nullopt;
	int64_t total = 0;
	size_t pos = 0;
	while (pos < value.size())
	{
		const char* start = value.c_str() + pos;
		char* end = nullptr;
		double number = strtod(start, &end);
		if (end == start || number < 0 || !std::isfinite(number))
			return std::nullopt;
		pos += end - start;
		double scale = 60;
		if (pos < value.size())
		{
			char unit = value[pos++];
			if (unit == 's')		scale = 1;
			else if (unit == 'm')	scale = 60;
			else if (unit == 'h')	scale = 3600;
			else					return std::nullopt;
		}
		total += (int64_t)std::llround(number * scale);
	}
	return total;
}

std::string FormatBytes(int64_t bytes)
{
	char buffer[32];
	if (bytes >= kGB)
	{
		double gb = (double)bytes / kGB;
		if (std::fabs(gb - std::round(gb)) < 0.05)
			snprintf(buffer, sizeof(buffer), "%.0f GB", std::round(gb));
		else
			snprintf(buffer, sizeof(buffer), "%.1f GB", gb);
	}
	else
		snprintf(buffer, sizeof(buffer), "%lld MB", (long long)(bytes / kMB));
	return buffer;
}

std::string FormatCores(double cores)
{
	char buffer[32];
	if (cores == std::floor(cores))
		snprintf(buffer, sizeof(buffer), "%.0f %s", cores, cores == 1 ? "core" : "cores");
	else
		snprintf(buffer, sizeof(buffer), "%.1f cores", cores);
	return buffer;
}

std::string FormatDuration(int64_t seconds)
{
	char buffer[32];
	if (seconds < 60)
		snprintf(buffer, sizeof(buffer), "%llds", (long long)seconds);
	else if (seconds < 3600)
		snprintf(buffer, sizeof(buffer), "%lldm", (long long)(seconds / 60));
	else if (seconds % 3600 < 60)
		snprintf(buffer, sizeof(buffer), "%lldh", (long long)(seconds / 3600));
	else
		snprintf(buffer, sizeof(buffer), "%lldh %lldm", (long long)(seconds / 3600), (long long)(seconds % 3600 / 60));
	return buffer;
}
