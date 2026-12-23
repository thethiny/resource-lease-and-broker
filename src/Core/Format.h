#pragma once
#include <cstdint>
#include <optional>
#include <string>

// Sizes: "3G", "512M", "1.5GB", "0". A bare number is GB.
std::optional<int64_t>	ParseSize(const std::string& text);
// Durations: "15m", "2h", "90s", "1h30m". A bare number is minutes.
std::optional<int64_t>	ParseDuration(const std::string& text);

std::string	FormatBytes(int64_t bytes);		// "3 GB", "4.5 GB", "512 MB"
std::string	FormatCores(double cores);		// "1 core", "4 cores", "0.5 cores"
std::string	FormatDuration(int64_t seconds);	// "15m", "2h 5m", "40s"
std::string	ToLower(std::string text);

constexpr int64_t kMB = 1024ll * 1024;
constexpr int64_t kGB = 1024ll * kMB;
