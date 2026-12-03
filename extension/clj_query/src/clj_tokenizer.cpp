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

static bool IsOperatorSymbol(const string &sql, idx_t start, idx_t end) {
	for (idx_t i = start; i < end; i++) {
		if (!Tokenizer::CharacterIsOperator(sql[i])) {
			return false;
		}
	}
	return true;
}

bool CljTokenizer::TokenizeInput(TokenizerBehavior &behavior) const {
	auto &sql = behavior.sql;
	idx_t i = 0;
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
			i++;
			continue;
		}
		if (c == '(' || c == ')' || c == '[' || c == ']' || c == '{' || c == '}') {
			behavior.PushToken(i, i + 1, TokenType::OPERATOR);
			i++;
			continue;
		}
		if (c == '"' || c == '\'') {
			auto start = i++;
			bool terminated = false;
			while (i < sql.size()) {
				if (sql[i] == '\\' && c == '"') {
					i += 2;
					continue;
				}
				if (sql[i] == c) {
					// SQL-style doubled quote inside a single-quoted string
					if (c == '\'' && i + 1 < sql.size() && sql[i + 1] == '\'') {
						i += 2;
						continue;
					}
					terminated = true;
					i++;
					break;
				}
				i++;
			}
			if (!terminated) {
				throw ParserException::SyntaxError(sql, "unterminated string literal", optional_idx(start));
			}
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
