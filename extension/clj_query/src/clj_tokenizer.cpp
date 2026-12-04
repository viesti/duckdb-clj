#include "clj_tokenizer.hpp"

#include "duckdb/common/exception/parser_exception.hpp"

namespace duckdb {

namespace {

struct SqlStatementEnd {
	idx_t next;
};

//! Runs DuckDB's SQL tokenizer over a suffix of the input and forwards its tokens to the outer behavior.
//! The base tokenizer appends some tokens to `tokens` directly, so they are flushed before each forwarded call.
class SqlSuffixBehavior final : public TokenizerBehavior {
public:
	SqlSuffixBehavior(const string &suffix, TokenizerBehavior &outer, idx_t offset)
	    : TokenizerBehavior(suffix), outer(outer), offset(offset) {
	}

	void Flush() {
		for (auto &token : tokens) {
			auto start = offset + token.offset;
			outer.PushToken(start, start + token.length, token.type, token.unterminated);
		}
		tokens.clear();
	}

	void PushToken(idx_t start, idx_t end, TokenType type, bool unterminated) override {
		Flush();
		outer.PushToken(offset + start, offset + end, type, unterminated);
	}

	void OnStatementEnd(idx_t pos) override {
		Flush();
		outer.OnStatementEnd(offset + pos);
		// stops the base tokenizer, which would otherwise read the following Clojure statements as SQL
		throw SqlStatementEnd {offset + pos + 1};
	}

	void OnLastToken(const Tokenizer &tokenizer, TokenizeState state, string last_word, idx_t last_pos) override {
		Flush();
		outer.OnLastToken(tokenizer, state, std::move(last_word), offset + last_pos);
	}

private:
	TokenizerBehavior &outer;
	idx_t offset;
};

} // namespace

idx_t CljTokenizer::TokenizeSql(TokenizerBehavior &behavior, idx_t start) const {
	auto suffix = behavior.sql.substr(start);
	SqlSuffixBehavior sql_behavior(suffix, behavior, start);
	try {
		Tokenizer::TokenizeInput(sql_behavior);
	} catch (SqlStatementEnd &end) {
		return end.next;
	}
	// the base tokenizer ended the suffix with its own terminator; the outer one is appended later
	sql_behavior.tokens.pop_back();
	sql_behavior.Flush();
	return behavior.sql.size();
}

//! Pushes a token, through the behavior when the text is still at `offset` in the source, or directly when the token
//! came from a macro expansion.
static void EmitToken(TokenizerBehavior &behavior, const string &text, idx_t offset, TokenType type) {
	auto &sql = behavior.sql;
	if (offset + text.size() <= sql.size() && sql.compare(offset, text.size(), text) == 0) {
		behavior.PushToken(offset, offset + text.size(), type);
	} else {
		behavior.tokens.emplace_back(text, offset, type);
	}
}

static void EmitForm(TokenizerBehavior &behavior, const CljForm &form) {
	static const char *const OPENERS[] = {"", "(", "[", "{", "#{", "#("};
	static const char *const CLOSERS[] = {"", ")", "]", "}", "}", ")"};
	if (form.kind == CljForm::Kind::ATOM) {
		EmitToken(behavior, form.text, form.offset, form.type);
		return;
	}
	auto kind = static_cast<idx_t>(form.kind);
	EmitToken(behavior, OPENERS[kind], form.offset, TokenType::OPERATOR);
	for (auto &child : form.children) {
		EmitForm(behavior, child);
	}
	if (form.complete) {
		EmitToken(behavior, CLOSERS[kind], form.close_offset, TokenType::OPERATOR);
	}
}

bool CljTokenizer::TokenizeInput(TokenizerBehavior &behavior) const {
	auto &sql = behavior.sql;
	idx_t i = 0;
	bool statement_start = true;
	while (i < sql.size()) {
		auto next = SkipCljTrivia(sql, i);
		if (next != i) {
			i = next;
			continue;
		}
		if (sql[i] == ';') {
			behavior.OnStatementEnd(i);
			statement_start = true;
			i++;
			continue;
		}
		if (statement_start && sql[i] != '(') {
			i = TokenizeSql(behavior, i);
			continue;
		}
		statement_start = false;
		auto form = ReadCljForm(sql, i);
		if (form.complete && form.Head() == "defmacro") {
			// recorded while reading, so later statements in the same input can already use the macro
			macros->Define(form);
		} else {
			form = macros->Expand(std::move(form));
		}
		EmitForm(behavior, form);
	}
	behavior.tokens.emplace_back("", sql.size(), behavior.GetTerminator());
	return behavior.GetTerminator() == TokenType::END_OF_INPUT_AUTOCOMPLETE;
}

} // namespace duckdb
