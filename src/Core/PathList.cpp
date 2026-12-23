#include "PathList.h"
#include <cwctype>
#include <vector>

static std::vector<std::wstring> Split(const std::wstring& path)
{
	std::vector<std::wstring> parts;
	size_t start = 0;
	while (start <= path.size())
	{
		size_t end = path.find(L';', start);
		if (end == std::wstring::npos)
			end = path.size();
		if (end > start)
			parts.push_back(path.substr(start, end - start));
		start = end + 1;
	}
	return parts;
}

static std::wstring Join(const std::vector<std::wstring>& parts)
{
	std::wstring path;
	for (const auto& part : parts)
		path += (path.empty() ? L"" : L";") + part;
	return path;
}

static bool Same(std::wstring a, std::wstring b)
{
	while (!a.empty() && (a.back() == L'\\' || a.back() == L'/'))
		a.pop_back();
	while (!b.empty() && (b.back() == L'\\' || b.back() == L'/'))
		b.pop_back();
	if (a.size() != b.size())
		return false;
	for (size_t i = 0; i < a.size(); i++)
		if (std::towlower(a[i]) != std::towlower(b[i]))
			return false;
	return true;
}

bool HasFolder(const std::wstring& path, const std::wstring& folder)
{
	for (const auto& part : Split(path))
		if (Same(part, folder))
			return true;
	return false;
}

std::wstring WithFolder(const std::wstring& path, const std::wstring& folder)
{
	if (HasFolder(path, folder))
		return path;
	std::vector<std::wstring> parts = Split(path);
	parts.push_back(folder);
	return Join(parts);
}

std::wstring WithoutFolder(const std::wstring& path, const std::wstring& folder)
{
	std::vector<std::wstring> parts;
	for (const auto& part : Split(path))
		if (!Same(part, folder))
			parts.push_back(part);
	return Join(parts);
}
