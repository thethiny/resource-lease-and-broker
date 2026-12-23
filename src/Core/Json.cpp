#include "Json.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

Json Json::Array()
{
	Json value;
	value.kind = Kind::Array;
	return value;
}

Json Json::Object()
{
	Json value;
	value.kind = Kind::Object;
	return value;
}

bool Json::AsBool(bool fallback) const
{
	return kind == Kind::Bool ? boolValue : fallback;
}

double Json::AsDouble(double fallback) const
{
	return kind == Kind::Number ? number : fallback;
}

int64_t Json::AsInt(int64_t fallback) const
{
	return kind == Kind::Number ? (int64_t)std::llround(number) : fallback;
}

const std::string& Json::AsString() const
{
	static const std::string empty;
	return kind == Kind::String ? text : empty;
}

bool Json::Has(const std::string& key) const
{
	for (const auto& member : members)
		if (member.first == key)
			return true;
	return false;
}

const Json& Json::operator[](const std::string& key) const
{
	static const Json null;
	for (const auto& member : members)
		if (member.first == key)
			return member.second;
	return null;
}

Json& Json::Set(const std::string& key, Json value)
{
	kind = Kind::Object;
	for (auto& member : members)
	{
		if (member.first == key)
		{
			member.second = std::move(value);
			return *this;
		}
	}
	members.emplace_back(key, std::move(value));
	return *this;
}

void Json::Push(Json value)
{
	kind = Kind::Array;
	items.push_back(std::move(value));
}

// Dump

static void DumpString(const std::string& value, std::string& out)
{
	out += '"';
	for (unsigned char c : value)
	{
		switch (c)
		{
		case '"':	out += "\\\"";	break;
		case '\\':	out += "\\\\";	break;
		case '\n':	out += "\\n";	break;
		case '\r':	out += "\\r";	break;
		case '\t':	out += "\\t";	break;
		default:
			if (c < 0x20)
			{
				char buffer[8];
				snprintf(buffer, sizeof(buffer), "\\u%04x", c);
				out += buffer;
			}
			else
				out += (char)c;
		}
	}
	out += '"';
}

void Json::DumpTo(std::string& out) const
{
	switch (kind)
	{
	case Kind::Null:	out += "null";	break;
	case Kind::Bool:	out += boolValue ? "true" : "false";	break;
	case Kind::Number:
	{
		char buffer[32];
		if (std::isfinite(number) && number == std::floor(number) && std::fabs(number) < 9e15)
			snprintf(buffer, sizeof(buffer), "%lld", (long long)number);
		else
			snprintf(buffer, sizeof(buffer), "%.17g", std::isfinite(number) ? number : 0.0);
		out += buffer;
		break;
	}
	case Kind::String:	DumpString(text, out);	break;
	case Kind::Array:
		out += '[';
		for (size_t i = 0; i < items.size(); i++)
		{
			if (i)
				out += ',';
			items[i].DumpTo(out);
		}
		out += ']';
		break;
	case Kind::Object:
		out += '{';
		for (size_t i = 0; i < members.size(); i++)
		{
			if (i)
				out += ',';
			DumpString(members[i].first, out);
			out += ':';
			members[i].second.DumpTo(out);
		}
		out += '}';
		break;
	}
}

std::string Json::Dump() const
{
	std::string out;
	DumpTo(out);
	return out;
}

// Parse

namespace
{
	struct Parser
	{
		const std::string&	src;
		size_t				pos = 0;
		int					depth = 0;

		void SkipSpace()
		{
			while (pos < src.size() && (src[pos] == ' ' || src[pos] == '\t' || src[pos] == '\n' || src[pos] == '\r'))
				pos++;
		}

		bool Literal(const char* word)
		{
			size_t length = strlen(word);
			if (src.compare(pos, length, word) != 0)
				return false;
			pos += length;
			return true;
		}

		static void AppendUtf8(uint32_t code, std::string& out)
		{
			if (code < 0x80)
				out += (char)code;
			else if (code < 0x800)
			{
				out += (char)(0xC0 | (code >> 6));
				out += (char)(0x80 | (code & 0x3F));
			}
			else if (code < 0x10000)
			{
				out += (char)(0xE0 | (code >> 12));
				out += (char)(0x80 | ((code >> 6) & 0x3F));
				out += (char)(0x80 | (code & 0x3F));
			}
			else
			{
				out += (char)(0xF0 | (code >> 18));
				out += (char)(0x80 | ((code >> 12) & 0x3F));
				out += (char)(0x80 | ((code >> 6) & 0x3F));
				out += (char)(0x80 | (code & 0x3F));
			}
		}

		bool Hex4(uint32_t& code)
		{
			if (pos + 4 > src.size())
				return false;
			code = 0;
			for (int i = 0; i < 4; i++)
			{
				char c = src[pos++];
				code <<= 4;
				if (c >= '0' && c <= '9')		code |= c - '0';
				else if (c >= 'a' && c <= 'f')	code |= c - 'a' + 10;
				else if (c >= 'A' && c <= 'F')	code |= c - 'A' + 10;
				else							return false;
			}
			return true;
		}

		bool String(std::string& out)
		{
			if (pos >= src.size() || src[pos] != '"')
				return false;
			pos++;
			while (pos < src.size())
			{
				char c = src[pos++];
				if (c == '"')
					return true;
				if (c != '\\')
				{
					out += c;
					continue;
				}
				if (pos >= src.size())
					return false;
				char escape = src[pos++];
				switch (escape)
				{
				case '"':	out += '"';		break;
				case '\\':	out += '\\';	break;
				case '/':	out += '/';		break;
				case 'b':	out += '\b';	break;
				case 'f':	out += '\f';	break;
				case 'n':	out += '\n';	break;
				case 'r':	out += '\r';	break;
				case 't':	out += '\t';	break;
				case 'u':
				{
					uint32_t code;
					if (!Hex4(code))
						return false;
					// Surrogate pair
					if (code >= 0xD800 && code <= 0xDBFF && src.compare(pos, 2, "\\u") == 0)
					{
						pos += 2;
						uint32_t low;
						if (!Hex4(low) || low < 0xDC00 || low > 0xDFFF)
							return false;
						code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
					}
					AppendUtf8(code, out);
					break;
				}
				default:
					return false;
				}
			}
			return false;
		}

		bool Value(Json& out)
		{
			if (++depth > 64)
				return false;
			SkipSpace();
			if (pos >= src.size())
				return false;
			char c = src[pos];
			bool ok = true;
			if (c == '{')
			{
				pos++;
				out = Json::Object();
				SkipSpace();
				if (pos < src.size() && src[pos] == '}')
					pos++;
				else
				{
					for (;;)
					{
						SkipSpace();
						std::string key;
						if (!String(key))
							return false;
						SkipSpace();
						if (pos >= src.size() || src[pos++] != ':')
							return false;
						Json member;
						if (!Value(member))
							return false;
						out.Set(key, std::move(member));
						SkipSpace();
						if (pos >= src.size())
							return false;
						if (src[pos] == ',')
						{
							pos++;
							continue;
						}
						if (src[pos++] != '}')
							return false;
						break;
					}
				}
			}
			else if (c == '[')
			{
				pos++;
				out = Json::Array();
				SkipSpace();
				if (pos < src.size() && src[pos] == ']')
					pos++;
				else
				{
					for (;;)
					{
						Json item;
						if (!Value(item))
							return false;
						out.Push(std::move(item));
						SkipSpace();
						if (pos >= src.size())
							return false;
						if (src[pos] == ',')
						{
							pos++;
							continue;
						}
						if (src[pos++] != ']')
							return false;
						break;
					}
				}
			}
			else if (c == '"')
			{
				std::string value;
				ok = String(value);
				out = Json(std::move(value));
			}
			else if (Literal("true"))
				out = Json(true);
			else if (Literal("false"))
				out = Json(false);
			else if (Literal("null"))
				out = Json();
			else
			{
				const char* start = src.c_str() + pos;
				char* end = nullptr;
				double number = strtod(start, &end);
				if (end == start)
					return false;
				pos += end - start;
				out = Json(number);
			}
			depth--;
			return ok;
		}
	};
}

std::optional<Json> Json::Parse(const std::string& source)
{
	Parser parser{ source };
	Json value;
	if (!parser.Value(value))
		return std::nullopt;
	parser.SkipSpace();
	if (parser.pos != source.size())
		return std::nullopt;
	return value;
}
