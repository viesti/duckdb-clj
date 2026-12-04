#include "clj_reader.hpp"

#include "duckdb/common/exception/parser_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/peg/tokenizer/tokenizer.hpp"

namespace duckdb {

static constexpr idx_t MAX_EXPANSION_DEPTH = 100;

string CljForm::Head() const {
	if (kind != Kind::LIST || children.empty() || children[0].kind != Kind::ATOM) {
		return string();
	}
	return children[0].text;
}

CljForm CljForm::Atom(string text, TokenType type, idx_t offset) {
	CljForm form;
	form.text = std::move(text);
	form.type = type;
	form.offset = offset;
	return form;
}

CljForm CljForm::List(vector<CljForm> children, idx_t offset) {
	CljForm form;
	form.kind = Kind::LIST;
	form.children = std::move(children);
	form.offset = offset;
	form.close_offset = offset;
	return form;
}

bool IsCljDelimiter(char c) {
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

idx_t SkipCljString(const string &source, idx_t start) {
	auto quote = source[start];
	idx_t i = start + 1;
	while (i < source.size()) {
		if (source[i] == '\\' && quote == '"') {
			i += 2;
			continue;
		}
		if (source[i] == quote) {
			// SQL-style doubled quote inside a single-quoted string
			if (quote == '\'' && i + 1 < source.size() && source[i + 1] == '\'') {
				i += 2;
				continue;
			}
			return i + 1;
		}
		i++;
	}
	throw ParserException::SyntaxError(source, "unterminated string literal", optional_idx(start));
}

idx_t SkipCljTrivia(const string &source, idx_t pos) {
	while (pos < source.size()) {
		auto c = source[pos];
		if (StringUtil::CharacterIsSpace(c) || c == ',') {
			pos++;
		} else if (c == ';' && pos + 1 < source.size() && source[pos + 1] == ';') {
			while (pos < source.size() && source[pos] != '\n') {
				pos++;
			}
		} else if (c == '#' && pos + 1 < source.size() && source[pos + 1] == '_') {
			auto discard = pos;
			pos = SkipCljTrivia(source, pos + 2);
			if (pos >= source.size() || source[pos] == ')' || source[pos] == ']' || source[pos] == '}' ||
			    source[pos] == ';') {
				throw ParserException::SyntaxError(source, "#_ must be followed by a form to discard",
				                                   optional_idx(discard));
			}
			auto form = ReadCljForm(source, pos);
			if (!form.complete) {
				throw ParserException::SyntaxError(source, "unbalanced brackets in the form after #_",
				                                   optional_idx(discard));
			}
		} else {
			break;
		}
	}
	return pos;
}

static bool IsOperatorSymbol(const string &source, idx_t start, idx_t end) {
	for (idx_t i = start; i < end; i++) {
		if (!Tokenizer::CharacterIsOperator(source[i])) {
			return false;
		}
	}
	return true;
}

CljForm ReadCljForm(const string &source, idx_t &pos) {
	CljForm form;
	form.offset = pos;
	auto c = source[pos];
	auto next = pos + 1 < source.size() ? source[pos + 1] : '\0';
	char close = '\0';
	idx_t open_length = 1;
	if (c == '(') {
		form.kind = CljForm::Kind::LIST;
		close = ')';
	} else if (c == '[') {
		form.kind = CljForm::Kind::VECTOR;
		close = ']';
	} else if (c == '{') {
		form.kind = CljForm::Kind::MAP;
		close = '}';
	} else if (c == '#' && next == '{') {
		form.kind = CljForm::Kind::SET;
		close = '}';
		open_length = 2;
	} else if (c == '#' && next == '(') {
		form.kind = CljForm::Kind::FN;
		close = ')';
		open_length = 2;
	}
	if (close != '\0') {
		pos += open_length;
		while (true) {
			pos = SkipCljTrivia(source, pos);
			// a statement that ends inside a form is left for the parser to report
			if (pos >= source.size() || source[pos] == ';') {
				form.complete = false;
				return form;
			}
			if (source[pos] == close) {
				form.close_offset = pos++;
				return form;
			}
			if (source[pos] == ')' || source[pos] == ']' || source[pos] == '}') {
				throw ParserException::SyntaxError(source, StringUtil::Format("unexpected '%c'", source[pos]),
				                                   optional_idx(pos));
			}
			auto child = ReadCljForm(source, pos);
			auto child_complete = child.complete;
			form.children.push_back(std::move(child));
			if (!child_complete) {
				form.complete = false;
				return form;
			}
		}
	}
	if (c == ')' || c == ']' || c == '}') {
		throw ParserException::SyntaxError(source, StringUtil::Format("unexpected '%c'", c), optional_idx(pos));
	}
	auto start = pos;
	if (c == '"' || c == '\'') {
		pos = SkipCljString(source, start);
		return CljForm::Atom(source.substr(start, pos - start), TokenType::STRING_LITERAL, start);
	}
	while (pos < source.size() && !IsCljDelimiter(source[pos])) {
		pos++;
	}
	auto numeric = StringUtil::CharacterIsDigit(source[start]) ||
	               ((source[start] == '-' || source[start] == '+') && start + 1 < pos &&
	                StringUtil::CharacterIsDigit(source[start + 1]));
	auto type = numeric ? TokenType::NUMBER_LITERAL
	                    : (IsOperatorSymbol(source, start, pos) ? TokenType::OPERATOR : TokenType::IDENTIFIER);
	return CljForm::Atom(source.substr(start, pos - start), type, start);
}

//===--------------------------------------------------------------------===//
// Macros
//===--------------------------------------------------------------------===//
void CljMacros::Define(const CljForm &definition) {
	auto &forms = definition.children;
	if (forms.size() != 4 || forms[1].kind != CljForm::Kind::ATOM || forms[2].kind != CljForm::Kind::VECTOR) {
		throw ParserException("Expected (defmacro name [params] body)");
	}
	Macro macro;
	for (auto &param : forms[2].children) {
		if (param.kind != CljForm::Kind::ATOM || param.type != TokenType::IDENTIFIER) {
			throw ParserException("defmacro parameters must be symbols");
		}
		macro.params.push_back(param.text);
	}
	macro.body = forms[3];
	lock_guard<mutex> guard(lock);
	macros[forms[1].text] = std::move(macro);
}

//! Moves every position in `form` to `offset`, so expanded code reports errors at the macro call.
static void Relocate(CljForm &form, idx_t offset) {
	form.offset = offset;
	form.close_offset = offset;
	for (auto &child : form.children) {
		Relocate(child, offset);
	}
}

static CljForm Substitute(const CljForm &body, const unordered_map<string, reference<const CljForm>> &bindings,
                          idx_t offset) {
	if (body.kind == CljForm::Kind::ATOM) {
		auto entry = body.type == TokenType::IDENTIFIER ? bindings.find(body.text) : bindings.end();
		if (entry != bindings.end()) {
			return entry->second.get();
		}
		auto result = body;
		Relocate(result, offset);
		return result;
	}
	auto result = body;
	result.offset = offset;
	result.close_offset = offset;
	result.children.clear();
	for (auto &child : body.children) {
		result.children.push_back(Substitute(child, bindings, offset));
	}
	return result;
}

CljForm CljMacros::Expand(CljForm form) const {
	unordered_map<string, Macro> snapshot;
	{
		lock_guard<mutex> guard(lock);
		if (macros.empty()) {
			return form;
		}
		snapshot = macros;
	}
	return Expand(std::move(form), snapshot, 0);
}

CljForm CljMacros::Expand(CljForm form, const unordered_map<string, Macro> &macros, idx_t depth) const {
	if (depth > MAX_EXPANSION_DEPTH) {
		throw ParserException("Macro expansion is nested more than %d levels deep", MAX_EXPANSION_DEPTH);
	}
	if (!form.complete || form.kind == CljForm::Kind::ATOM) {
		return form;
	}
	auto head = form.Head();
	auto is_macro_call = [&](const CljForm &step) {
		auto name = step.kind == CljForm::Kind::ATOM ? step.text : step.Head();
		return !name.empty() && macros.count(name) > 0;
	};
	if ((head == "->" || head == "->>") && form.children.size() > 2) {
		for (idx_t i = 2; i < form.children.size(); i++) {
			if (!is_macro_call(form.children[i])) {
				continue;
			}
			// the stages before the macro become its threaded argument, as in Clojure
			CljForm threaded;
			if (i == 2) {
				threaded = form.children[1];
			} else {
				threaded = CljForm::List(vector<CljForm>(form.children.begin(), form.children.begin() + i),
				                         form.offset);
			}
			auto &step = form.children[i];
			CljForm call;
			if (step.kind == CljForm::Kind::ATOM) {
				call = CljForm::List({step, std::move(threaded)}, step.offset);
			} else {
				call = step;
				auto at = head == "->" ? call.children.begin() + 1 : call.children.end();
				call.children.insert(at, std::move(threaded));
			}
			if (i + 1 == form.children.size()) {
				return Expand(std::move(call), macros, depth + 1);
			}
			vector<CljForm> rest {form.children[0], std::move(call)};
			rest.insert(rest.end(), form.children.begin() + i + 1, form.children.end());
			return Expand(CljForm::List(std::move(rest), form.offset), macros, depth + 1);
		}
	}
	auto entry = macros.find(head);
	if (entry != macros.end()) {
		auto &macro = entry->second;
		auto arg_count = form.children.size() - 1;
		if (arg_count != macro.params.size()) {
			throw ParserException("Macro %s takes %d arguments, got %d", head, macro.params.size(), arg_count);
		}
		unordered_map<string, reference<const CljForm>> bindings;
		for (idx_t i = 0; i < arg_count; i++) {
			bindings.emplace(macro.params[i], form.children[i + 1]);
		}
		return Expand(Substitute(macro.body, bindings, form.offset), macros, depth + 1);
	}
	for (auto &child : form.children) {
		child = Expand(std::move(child), macros, depth + 1);
	}
	return form;
}

} // namespace duckdb
