#pragma once

#include "duckdb/parser/peg/tokenizer/tokenizer.hpp"

namespace duckdb {

//! Splits Clojure-style source into tokens: brackets, strings, numbers and symbols.
//! A single `;` ends a statement and `;;` starts a line comment; commas are whitespace; `#_` drops the next form.
//! A statement that does not start with `(` is SQL and goes through DuckDB's own tokenizer.
class CljTokenizer final : public Tokenizer {
public:
	explicit CljTokenizer(const PEGKeywordHelper &keyword_helper) : Tokenizer(keyword_helper) {
	}

	bool TokenizeInput(TokenizerBehavior &behavior) const override;

	static bool IsDelimiter(char c);

private:
	//! Tokenizes the SQL statement at `start` and returns the position after its `;`, or the end of input.
	idx_t TokenizeSql(TokenizerBehavior &behavior, idx_t start) const;
};

} // namespace duckdb
