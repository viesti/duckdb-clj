#pragma once

#include "duckdb/parser/peg/tokenizer/tokenizer.hpp"

namespace duckdb {

//! Splits Clojure-style source into tokens: brackets, strings, numbers and symbols.
//! A single `;` ends a statement and `;;` starts a line comment; commas are whitespace.
class CljTokenizer final : public Tokenizer {
public:
	explicit CljTokenizer(const PEGKeywordHelper &keyword_helper) : Tokenizer(keyword_helper) {
	}

	bool TokenizeInput(TokenizerBehavior &behavior) const override;

	static bool IsDelimiter(char c);
};

} // namespace duckdb
