#pragma once
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

// Small JSON value for the pipe protocol and the state file. Objects keep insertion order.
class Json
{
public:
	enum class Kind { Null, Bool, Number, String, Array, Object };

	Json() = default;
	Json(std::nullptr_t) {}
	Json(bool value) : kind(Kind::Bool), boolValue(value) {}
	Json(int value) : kind(Kind::Number), number(value) {}
	Json(int64_t value) : kind(Kind::Number), number((double)value) {}
	Json(uint64_t value) : kind(Kind::Number), number((double)value) {}
	Json(double value) : kind(Kind::Number), number(value) {}
	Json(const char* value) : kind(Kind::String), text(value) {}
	Json(std::string value) : kind(Kind::String), text(std::move(value)) {}

	static Json Array();
	static Json Object();

	Kind		GetKind() const		{ return kind; }
	bool		IsNull() const		{ return kind == Kind::Null; }
	bool		IsNumber() const	{ return kind == Kind::Number; }
	bool		IsString() const	{ return kind == Kind::String; }
	bool		IsArray() const		{ return kind == Kind::Array; }
	bool		IsObject() const	{ return kind == Kind::Object; }

	bool				AsBool(bool fallback = false) const;
	double				AsDouble(double fallback = 0) const;
	int64_t				AsInt(int64_t fallback = 0) const;
	const std::string&	AsString() const;

	// Object
	bool		Has(const std::string& key) const;
	const Json&	operator[](const std::string& key) const;	// Null when missing
	Json&		Set(const std::string& key, Json value);
	const std::vector<std::pair<std::string, Json>>& Members() const { return members; }

	// Array
	void					Push(Json value);
	size_t					Size() const { return items.size(); }
	const Json&				operator[](size_t index) const { return items[index]; }
	const std::vector<Json>& Items() const { return items; }

	std::string					Dump() const;
	static std::optional<Json>	Parse(const std::string& source);

private:
	void DumpTo(std::string& out) const;

	Kind										kind = Kind::Null;
	bool										boolValue = false;
	double										number = 0;
	std::string									text;
	std::vector<Json>							items;
	std::vector<std::pair<std::string, Json>>	members;
};
