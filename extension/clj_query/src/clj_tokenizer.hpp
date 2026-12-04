#pragma once

#include "clj_reader.hpp"
#include "duckdb/parser/peg/tokenizer/tokenizer.hpp"

namespace duckdb {

//! Splits Clojure-style source into tokens: brackets, strings, numbers and symbols.
//! A single `;` ends a statement and `;;` starts a line comment; commas are whitespace; `#_` drops the next form.
//! A statement that does not start with `(` is SQL and goes through DuckDB's own tokenizer.
//! Each Clojure form is read whole and its macro calls are expanded before its tokens are emitted.
class CljTokenizer final : public Tokenizer {
public:
	CljTokenizer(const PEGKeywordHelper &keyword_helper, shared_ptr<CljMacros> macros)
	    : Tokenizer(keyword_helper), macros(std::move(macros)) {
	}

	bool TokenizeInput(TokenizerBehavior &behavior) const override;

private:
	//! Tokenizes the SQL statement at `start` and returns the position after its `;`, or the end of input.
	idx_t TokenizeSql(TokenizerBehavior &behavior, idx_t start) const;

	shared_ptr<CljMacros> macros;
};

} // namespace duckdb
