#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/mutex.hpp"
#include "duckdb/common/unordered_map.hpp"
#include "duckdb/parser/peg/token_type.hpp"

namespace duckdb {

//! An atom, or a bracketed collection of forms, read from Clojure-style source.
struct CljForm {
	enum class Kind : uint8_t { ATOM, LIST, VECTOR, MAP, SET, FN };

	Kind kind = Kind::ATOM;
	//! Token text of an atom.
	string text;
	TokenType type = TokenType::IDENTIFIER;
	//! Source position of the atom or opening bracket, used in error messages.
	idx_t offset = 0;
	//! Source position of the closing bracket.
	idx_t close_offset = 0;
	vector<CljForm> children;
	//! False when the input ended before the closing bracket.
	bool complete = true;

	//! Returns the text of a list's head atom, or an empty string.
	string Head() const;
	static CljForm Atom(string text, TokenType type, idx_t offset);
	static CljForm List(vector<CljForm> children, idx_t offset);
};

//! Holds the macros defined with `defmacro` for every connection of one database.
class CljMacros {
public:
	//! Records the macro defined by a complete `(defmacro name [params] body)` form.
	void Define(const CljForm &definition);
	//! Expands every macro call in `form`, including a macro used as a stage of `->` or `->>`.
	CljForm Expand(CljForm form) const;

private:
	struct Macro {
		vector<string> params;
		CljForm body;
	};

	CljForm Expand(CljForm form, const unordered_map<string, Macro> &macros, idx_t depth) const;

	mutable mutex lock;
	unordered_map<string, Macro> macros;
};

//! Reads the form that starts at `pos` and advances `pos` past it.
CljForm ReadCljForm(const string &source, idx_t &pos);
//! Returns the position of the next form after whitespace, commas, `;;` comments and `#_` forms.
idx_t SkipCljTrivia(const string &source, idx_t pos);
//! Returns the position after the string literal that opens at `start`.
idx_t SkipCljString(const string &source, idx_t start);
bool IsCljDelimiter(char c);

} // namespace duckdb
