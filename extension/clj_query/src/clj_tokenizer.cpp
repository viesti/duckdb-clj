#include "clj_tokenizer.hpp"

#include "duckdb/common/exception/parser_exception.hpp"

namespace duckdb {

bool CljTokenizer::IsDelimiter(char c) {
	switch (c) {
	case '(':
	case ')':
	case '[':
	case ']':
	case '{':
	case '}':
	case '"':
	case '\'':
	case ';':
	case ',':
		return true;
	default:
		return StringUtil::CharacterIsSpace(c);
	}
}

//! Returns the position after the string literal that opens at `start`.
static idx_t SkipString(const string &sql, idx_t start) {
	auto quote = sql[start];
	idx_t i = start + 1;
	while (i < sql.size()) {
		if (sql[i] == '\\' && quote == '"') {
			i += 2;
			continue;
		}
		if (sql[i] == quote) {
			if (quote == '\'' && i + 1 < sql.size() && sql[i + 1] == '\'') {
				i += 2;
				continue;
			}
			return i + 1;
		}
		i++;
	}
	throw ParserException::SyntaxError(sql, "unterminated string literal", optional_idx(start));
}

//! Returns the position after the next form, for `#_`. A `#_` inside it discards one more form, as in Clojure.
static idx_t SkipForm(const string &sql, idx_t start, idx_t discard_pos) {
	idx_t i = start;
	while (i < sql.size()) {
		if (StringUtil::CharacterIsSpace(sql[i]) || sql[i] == ',') {
			i++;
		} else if (sql[i] == ';' && i + 1 < sql.size() && sql[i + 1] == ';') {
			while (i < sql.size() && sql[i] != '\n') {
				i++;
			}
		} else {
			break;
		}
	}
	if (i >= sql.size() || sql[i] == ')' || sql[i] == ']' || sql[i] == '}' || sql[i] == ';') {
		throw ParserException::SyntaxError(sql, "#_ must be followed by a form to discard", optional_idx(discard_pos));
	}
	if (sql[i] == '#' && i + 1 < sql.size() && sql[i + 1] == '_') {
		return SkipForm(sql, SkipForm(sql, i + 2, i), discard_pos);
	}
	if (sql[i] == '"' || sql[i] == '\'') {
		return SkipString(sql, i);
	}
	if (sql[i] == '#' && i + 1 < sql.size() && (sql[i + 1] == '{' || sql[i + 1] == '(')) {
		i++;
	}
	if (sql[i] != '(' && sql[i] != '[' && sql[i] != '{') {
		while (i < sql.size() && !CljTokenizer::IsDelimiter(sql[i])) {
			i++;
		}
		return i;
	}
	idx_t depth = 0;
	while (i < sql.size()) {
		auto c = sql[i];
		if (c == '"' || c == '\'') {
			i = SkipString(sql, i);
			continue;
		}
		if (c == ';' && i + 1 < sql.size() && sql[i + 1] == ';') {
			while (i < sql.size() && sql[i] != '\n') {
				i++;
			}
			continue;
		}
		if (c == '(' || c == '[' || c == '{') {
			depth++;
		} else if (c == ')' || c == ']' || c == '}') {
			if (--depth == 0) {
				return i + 1;
			}
		}
		i++;
	}
	throw ParserException::SyntaxError(sql, "unbalanced brackets in the form after #_", optional_idx(discard_pos));
}

static bool IsOperatorSymbol(const string &sql, idx_t start, idx_t end) {
	for (idx_t i = start; i < end; i++) {
		if (!Tokenizer::CharacterIsOperator(sql[i])) {
			return false;
		}
	}
	return true;
}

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

bool CljTokenizer::TokenizeInput(TokenizerBehavior &behavior) const {
	auto &sql = behavior.sql;
	idx_t i = 0;
	bool statement_start = true;
	while (i < sql.size()) {
		char c = sql[i];
		if (StringUtil::CharacterIsSpace(c) || c == ',') {
			i++;
			continue;
		}
		if (c == ';') {
			if (i + 1 < sql.size() && sql[i + 1] == ';') {
				while (i < sql.size() && sql[i] != '\n') {
					i++;
				}
				continue;
			}
			behavior.OnStatementEnd(i);
			statement_start = true;
			i++;
			continue;
		}
		if (c == '#' && i + 1 < sql.size() && sql[i + 1] == '_') {
			i = SkipForm(sql, i + 2, i);
			continue;
		}
		if (statement_start && c != '(') {
			i = TokenizeSql(behavior, i);
			continue;
		}
		statement_start = false;
		if (c == '#' && i + 1 < sql.size() && (sql[i + 1] == '{' || sql[i + 1] == '(')) {
			behavior.PushToken(i, i + 2, TokenType::OPERATOR);
			i += 2;
			continue;
		}
		if (c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}') {
			behavior.PushToken(i, i + 1, TokenType::OPERATOR);
			i++;
			continue;
		}
		if (c == '"' || c == '\'') {
			auto start = i;
			i = SkipString(sql, start);
			behavior.PushToken(start, i, TokenType::STRING_LITERAL);
			continue;
		}
		auto start = i;
		while (i < sql.size() && !IsDelimiter(sql[i])) {
			i++;
		}
		bool numeric = StringUtil::CharacterIsDigit(sql[start]) ||
		               ((sql[start] == '-' || sql[start] == '+') && start + 1 < i &&
		                StringUtil::CharacterIsDigit(sql[start + 1]));
		if (numeric) {
			behavior.PushToken(start, i, TokenType::NUMBER_LITERAL);
		} else if (IsOperatorSymbol(sql, start, i)) {
			behavior.PushToken(start, i, TokenType::OPERATOR);
		} else {
			behavior.PushToken(start, i, TokenType::IDENTIFIER);
		}
	}
	behavior.tokens.emplace_back("", sql.size(), behavior.GetTerminator());
	return behavior.GetTerminator() == TokenType::END_OF_INPUT_AUTOCOMPLETE;
}

} // namespace duckdb
