#pragma once
#include <string>

// A PATH value ("C:\a;C:\b") with one folder added or taken out. Comparisons ignore case and a trailing backslash,
// and empty entries are dropped; the order of the rest is kept.
//   WithFolder(L"C:\\a;C:\\b", L"C:\\c")		-> L"C:\\a;C:\\b;C:\\c"
//   WithFolder(L"C:\\a;C:\\B\\", L"c:\\b")	-> unchanged
//   WithoutFolder(L"C:\\a;C:\\b;C:\\c", L"c:\\B")	-> L"C:\\a;C:\\c"
std::wstring	WithFolder(const std::wstring& path, const std::wstring& folder);
std::wstring	WithoutFolder(const std::wstring& path, const std::wstring& folder);
bool			HasFolder(const std::wstring& path, const std::wstring& folder);
