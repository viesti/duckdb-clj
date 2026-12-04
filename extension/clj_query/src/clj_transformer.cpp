#include "clj_transformer.hpp"


#include "duckdb/common/exception/parser_exception.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/function/macro_function.hpp"
#include "duckdb/function/scalar_macro_function.hpp"
#include "duckdb/function/table_macro_function.hpp"
#include "duckdb/parser/expression/case_expression.hpp"
#include "duckdb/parser/expression/cast_expression.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/comparison_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/lambda_expression.hpp"
#include "duckdb/parser/expression/operator_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/expression/type_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/expression/window_expression.hpp"
#include "duckdb/parser/parsed_data/create_macro_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/result_modifier.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/basetableref.hpp"
#include "duckdb/parser/tableref/expressionlistref.hpp"
#include "duckdb/parser/tableref/joinref.hpp"
#include "duckdb/parser/tableref/subqueryref.hpp"
#include "duckdb/parser/tableref/table_function_ref.hpp"

#include <atomic>

namespace duckdb {

//===--------------------------------------------------------------------===//
// Parse tree navigation
//===--------------------------------------------------------------------===//
static ParseResult &Resolve(ParseResult &parse_result) {
	auto current = &parse_result;
	while (true) {
		if (current->type == ParseResultType::OPTIONAL) {
			auto &optional = current->Cast<OptionalParseResult>();
			if (!optional.HasResult()) {
				return *current;
			}
			current = &optional.GetResult();
		} else if (current->type == ParseResultType::CHOICE) {
			current = &current->Cast<ChoiceParseResult>().GetResult();
		} else {
			return *current;
		}
	}
}

static bool IsFormNode(ParseResult &parse_result) {
	return parse_result.type == ParseResultType::TOKEN ||
	       (parse_result.type == ParseResultType::LIST && StringUtil::StartsWith(parse_result.Name(), "Clj"));
}

static void CollectForms(ParseResult &parse_result, vector<reference<ParseResult>> &result);

static void VisitChild(ParseResult &child, vector<reference<ParseResult>> &result) {
	auto &resolved = Resolve(child);
	if (IsFormNode(resolved)) {
		result.push_back(resolved);
	} else {
		CollectForms(resolved, result);
	}
}

static void CollectForms(ParseResult &parse_result, vector<reference<ParseResult>> &result) {
	switch (parse_result.type) {
	case ParseResultType::LIST:
		for (auto &child : parse_result.Cast<ListParseResult>().GetChildren()) {
			VisitChild(child.get(), result);
		}
		break;
	case ParseResultType::REPEAT:
		for (auto &child : parse_result.Cast<RepeatParseResult>().GetChildren()) {
			VisitChild(child.get(), result);
		}
		break;
	case ParseResultType::OPTIONAL: {
		auto &optional = parse_result.Cast<OptionalParseResult>();
		if (optional.HasResult()) {
			VisitChild(optional.GetResult(), result);
		}
		break;
	}
	case ParseResultType::CHOICE:
		VisitChild(parse_result.Cast<ChoiceParseResult>().GetResult(), result);
		break;
	default:
		break;
	}
}

vector<reference<ParseResult>> CljTransformer::Args(ParseResult &parse_result) {
	vector<reference<ParseResult>> result;
	CollectForms(Resolve(parse_result), result);
	return result;
}

static bool IsPassThroughRule(const string &name) {
	static const unordered_set<string> PASS_THROUGH {"CljStatement", "CljRelation", "CljSource", "CljBody",
	                                                 "CljExpr",      "CljStage",    "CljSelectItem", "CljOrderItem"};
	return PASS_THROUGH.count(name) > 0;
}

ParseResult &CljTransformer::Unwrap(ParseResult &parse_result) {
	auto current = &Resolve(parse_result);
	while (current->type == ParseResultType::LIST && IsPassThroughRule(current->Name())) {
		auto args = Args(*current);
		if (args.size() != 1) {
			throw InternalException("Rule %s should wrap exactly one form", current->Name());
		}
		current = &Resolve(args[0].get());
	}
	return *current;
}

static string AtomTextOrEmpty(ParseResult &parse_result) {
	auto &node = CljTransformer::Unwrap(parse_result);
	return node.type == ParseResultType::TOKEN ? node.Cast<TokenParseResult>().text : string();
}

//! Text of the first grammar literal matched inside a rule, such as the keyword of `CljJoinKind`.
static string FirstKeyword(ParseResult &parse_result) {
	auto &node = Resolve(parse_result);
	if (node.type == ParseResultType::KEYWORD) {
		return node.Cast<KeywordParseResult>().keyword;
	}
	if (node.type == ParseResultType::LIST) {
		for (auto &child : node.Cast<ListParseResult>().GetChildren()) {
			auto keyword = FirstKeyword(child.get());
			if (!keyword.empty()) {
				return keyword;
			}
		}
	}
	return string();
}

string CljTransformer::AtomText(ParseResult &parse_result) {
	auto &node = Unwrap(parse_result);
	if (node.type != ParseResultType::TOKEN) {
		throw ParserException("Expected a symbol, found a %s form", node.Name());
	}
	return node.Cast<TokenParseResult>().text;
}

//! Maps a Clojure symbol to a SQL name: `:total-sales` and `total-sales` both become `total_sales`.
string CljTransformer::SqlName(const string &symbol) {
	auto name = symbol;
	if (StringUtil::StartsWith(name, ":")) {
		name = name.substr(1);
	}
	return StringUtil::Replace(name, "-", "_");
}

static vector<string> SplitQualified(const string &symbol) {
	auto name = CljTransformer::SqlName(symbol);
	vector<string> parts;
	string current;
	for (auto c : name) {
		if ((c == '.' || c == '/') && !current.empty()) {
			parts.push_back(current);
			current.clear();
		} else {
			current += c;
		}
	}
	parts.push_back(current);
	return parts;
}

static QualifiedName QualifiedFromSymbol(const string &symbol) {
	auto parts = SplitQualified(symbol);
	vector<Identifier> schema_path;
	for (idx_t i = 0; i + 1 < parts.size(); i++) {
		schema_path.emplace_back(parts[i]);
	}
	return QualifiedName(std::move(schema_path), Identifier(parts.back()));
}

//===--------------------------------------------------------------------===//
// Expressions
//===--------------------------------------------------------------------===//
static string UnescapeString(const string &text) {
	auto quote = text[0];
	string result;
	for (idx_t i = 1; i + 1 < text.size(); i++) {
		auto c = text[i];
		if (quote == '"' && c == '\\' && i + 2 < text.size()) {
			auto next = text[++i];
			switch (next) {
			case 'n':
				result += '\n';
				break;
			case 't':
				result += '\t';
				break;
			default:
				result += next;
			}
		} else if (quote == '\'' && c == '\'' && i + 2 < text.size() && text[i + 1] == '\'') {
			result += '\'';
			i++;
		} else {
			result += c;
		}
	}
	return result;
}

static bool IsNumberText(const string &text) {
	auto start = (text[0] == '-' || text[0] == '+') ? 1 : 0;
	return text.size() > idx_t(start) && StringUtil::CharacterIsDigit(text[start]);
}

static bool IsIntegerText(const string &text);

//! Starts the text of atoms made by `Placeholder`; the tokenizer never produces it.
static const char PLACEHOLDER_PREFIX = '\x01';

unique_ptr<ParsedExpression> CljTransformer::TransformAtom(const string &text) {
	if (text[0] == PLACEHOLDER_PREFIX) {
		auto &expr = placeholder_exprs[std::stoull(text.substr(1))];
		if (!expr) {
			throw InternalException("Placeholder %s was used twice", text.substr(1));
		}
		return std::move(expr);
	}
	if (in_fn_literal && text[0] == '%' && (text.size() == 1 || IsIntegerText(text.substr(1)))) {
		auto position = text.size() == 1 ? idx_t(1) : idx_t(std::stoull(text.substr(1)));
		fn_literal_arity = MaxValue(fn_literal_arity, position);
		return make_uniq<ColumnRefExpression>(Identifier("__p" + to_string(position)));
	}
	if (text[0] == '"' || text[0] == '\'') {
		return ConstantExpression::String(UnescapeString(text));
	}
	if (IsNumberText(text)) {
		if (text.find_first_of(".eE") == string::npos && text.size() < 18) {
			return ConstantExpression::Integer(std::stoll(text));
		}
		return ConstantExpression::Number(text);
	}
	if (text == "nil") {
		return make_uniq<ConstantExpression>(Literal::Null());
	}
	if (text == "true" || text == "false") {
		return make_uniq<ConstantExpression>(Literal::Boolean(text == "true"));
	}
	if (text == "*") {
		return make_uniq<StarExpression>();
	}
	vector<Identifier> names;
	for (auto &part : SplitQualified(text)) {
		names.emplace_back(part);
	}
	return make_uniq<ColumnRefExpression>(std::move(names));
}

vector<unique_ptr<ParsedExpression>> CljTransformer::TransformVector(ParseResult &parse_result) {
	auto &node = Unwrap(parse_result);
	if (node.Name() != "CljVec" && node.Name() != "CljSet") {
		throw ParserException("Expected a vector [...] or a set #{...}");
	}
	vector<unique_ptr<ParsedExpression>> result;
	for (auto &arg : Args(node)) {
		result.push_back(TransformExpression(arg.get()));
	}
	return result;
}

vector<unique_ptr<ParsedExpression>> CljTransformer::TransformBindings(ParseResult &parse_result) {
	vector<unique_ptr<ParsedExpression>> result;
	for (auto &pair : Args(parse_result)) {
		auto entry = Args(pair.get());
		auto expression = TransformExpression(entry[1].get());
		expression->SetAlias(Identifier(SqlName(AtomText(entry[0].get()))));
		result.push_back(std::move(expression));
	}
	return result;
}

static unique_ptr<ParsedExpression> Operator(const string &name, vector<unique_ptr<ParsedExpression>> children) {
	return make_uniq<FunctionExpression>(Identifier(name), std::move(children), nullptr, nullptr, false, true);
}

static unique_ptr<ParsedExpression> FoldOperator(const string &name, vector<unique_ptr<ParsedExpression>> args) {
	if (args.size() < 2) {
		return Operator(name, std::move(args));
	}
	auto result = std::move(args[0]);
	for (idx_t i = 1; i < args.size(); i++) {
		vector<unique_ptr<ParsedExpression>> pair;
		pair.push_back(std::move(result));
		pair.push_back(std::move(args[i]));
		result = Operator(name, std::move(pair));
	}
	return result;
}

static unique_ptr<ParsedExpression> Conjunction(ExpressionType type, vector<unique_ptr<ParsedExpression>> args) {
	if (args.size() == 1) {
		return std::move(args[0]);
	}
	return make_uniq<ConjunctionExpression>(type, std::move(args));
}

static optional<ExpressionType> ComparisonType(const string &head) {
	if (head == "=") {
		return ExpressionType::COMPARE_EQUAL;
	}
	if (head == "not=") {
		return ExpressionType::COMPARE_NOTEQUAL;
	}
	if (head == "<") {
		return ExpressionType::COMPARE_LESSTHAN;
	}
	if (head == ">") {
		return ExpressionType::COMPARE_GREATERTHAN;
	}
	if (head == "<=") {
		return ExpressionType::COMPARE_LESSTHANOREQUALTO;
	}
	if (head == ">=") {
		return ExpressionType::COMPARE_GREATERTHANOREQUALTO;
	}
	return std::nullopt;
}

ParseResult &CljTransformer::Placeholder(unique_ptr<ParsedExpression> expr) {
	auto text = string(1, PLACEHOLDER_PREFIX) + to_string(placeholder_exprs.size());
	placeholder_exprs.push_back(std::move(expr));
	placeholder_nodes.push_back(make_uniq<TokenParseResult>(text, optional_idx(), optional_idx()));
	return *placeholder_nodes.back();
}

static unique_ptr<ParsedExpression> Subscript(unique_ptr<ParsedExpression> base, unique_ptr<ParsedExpression> key) {
	vector<unique_ptr<ParsedExpression>> children;
	children.push_back(std::move(base));
	children.push_back(std::move(key));
	return make_uniq<OperatorExpression>(ExpressionType::ARRAY_EXTRACT, std::move(children));
}

static bool IsIntegerText(const string &text) {
	idx_t start = !text.empty() && text[0] == '-' ? 1 : 0;
	if (start >= text.size()) {
		return false;
	}
	for (idx_t i = start; i < text.size(); i++) {
		if (!StringUtil::CharacterIsDigit(text[i])) {
			return false;
		}
	}
	return true;
}

unique_ptr<ParsedExpression> CljTransformer::TransformKey(ParseResult &parse_result) {
	auto text = AtomTextOrEmpty(parse_result);
	if (!text.empty() && text[0] == ':') {
		return ConstantExpression::String(SqlName(text));
	}
	if (IsIntegerText(text)) {
		// Clojure counts positions from 0 and DuckDB lists from 1
		return ConstantExpression::Integer(std::stoll(text) + 1);
	}
	return TransformExpression(parse_result);
}

unique_ptr<ParsedExpression> CljTransformer::TransformMap(ParseResult &parse_result) {
	auto forms = Args(parse_result);
	if (forms.size() % 2 != 0) {
		throw ParserException("A map {...} needs a value for every key");
	}
	vector<FunctionArgument> fields;
	for (idx_t i = 0; i < forms.size(); i += 2) {
		auto key = AtomTextOrEmpty(forms[i].get());
		string name;
		if (!key.empty() && key[0] == ':') {
			name = SqlName(key);
		} else if (!key.empty() && (key[0] == '"' || key[0] == '\'')) {
			name = UnescapeString(key);
		} else {
			throw ParserException("Map keys must be keywords or strings, found %s", key.empty() ? "a form" : key);
		}
		fields.emplace_back(Identifier(name), TransformExpression(forms[i + 1].get()));
	}
	return make_uniq<FunctionExpression>(Identifier("struct_pack"), std::move(fields));
}

//! Returns the DuckDB type name for a type keyword such as `:int` or `:string`.
static string TypeName(const string &keyword) {
	static const unordered_map<string, string> TYPES {
	    {"int", "INTEGER"},     {"integer", "INTEGER"}, {"long", "BIGINT"},     {"bigint", "BIGINT"},
	    {"double", "DOUBLE"},   {"float", "DOUBLE"},    {"string", "VARCHAR"},  {"varchar", "VARCHAR"},
	    {"text", "VARCHAR"},    {"bool", "BOOLEAN"},    {"boolean", "BOOLEAN"}, {"date", "DATE"},
	    {"timestamp", "TIMESTAMP"}, {"json", "JSON"}};
	auto name = StringUtil::Lower(keyword.substr(1));
	auto entry = TYPES.find(name);
	return entry == TYPES.end() ? StringUtil::Upper(name) : entry->second;
}

//! Renders a from-json shape such as `{:a :int :tags [:varchar]}` as the JSON structure DuckDB's from_json takes.
static string JsonShape(ParseResult &parse_result) {
	auto &node = CljTransformer::Unwrap(parse_result);
	if (node.type == ParseResultType::TOKEN) {
		auto text = node.Cast<TokenParseResult>().text;
		if (text.empty() || text[0] != ':') {
			throw ParserException("A from-json type is a keyword such as :int or :varchar, found %s", text);
		}
		return "\"" + TypeName(text) + "\"";
	}
	auto forms = CljTransformer::Args(node);
	if (node.Name() == "CljVec") {
		if (forms.size() != 1) {
			throw ParserException("A from-json list type has one element type, as in [:int]");
		}
		return "[" + JsonShape(forms[0].get()) + "]";
	}
	if (node.Name() == "CljMap") {
		if (forms.size() % 2 != 0) {
			throw ParserException("A from-json map needs a type for every key");
		}
		string result = "{";
		for (idx_t i = 0; i < forms.size(); i += 2) {
			auto key = AtomTextOrEmpty(forms[i].get());
			auto name = !key.empty() && key[0] == ':' ? CljTransformer::SqlName(key) : UnescapeString(key);
			result += (i > 0 ? ",\"" : "\"") + name + "\":" + JsonShape(forms[i + 1].get());
		}
		return result + "}";
	}
	throw ParserException("A from-json shape is a type keyword, a vector or a map");
}

//! Builds the target of `cast`: a type keyword such as `:double`, or a vector with parameters such as `[:decimal 10 2]`.
static unique_ptr<TypeExpression> CastType(ParseResult &parse_result) {
	auto &node = CljTransformer::Unwrap(parse_result);
	auto text = AtomTextOrEmpty(node);
	vector<unique_ptr<ParsedExpression>> params;
	if (node.type != ParseResultType::TOKEN && node.Name() == "CljVec") {
		auto forms = CljTransformer::Args(node);
		text = forms.empty() ? string() : AtomTextOrEmpty(forms[0].get());
		for (idx_t i = 1; i < forms.size(); i++) {
			auto param = AtomTextOrEmpty(forms[i].get());
			if (param.empty() || !StringUtil::CharacterIsDigit(param[0])) {
				throw ParserException("A type parameter is a number, as in [:decimal 10 2], found %s", param);
			}
			params.push_back(ConstantExpression::Integer(std::stoll(param)));
		}
	}
	if (text.empty() || text[0] != ':') {
		throw ParserException("A cast type is a keyword such as :double, or a vector such as [:decimal 10 2]");
	}
	return make_uniq<TypeExpression>(TypeName(text), std::move(params));
}

static vector<string> Parameters(idx_t arity) {
	vector<string> result;
	for (idx_t i = 1; i <= MaxValue<idx_t>(arity, 1); i++) {
		result.push_back("__p" + to_string(i));
	}
	return result;
}

unique_ptr<ParsedExpression> CljTransformer::TransformFnLiteral(ParseResult &parse_result) {
	if (in_fn_literal) {
		throw ParserException("#(...) literals cannot be nested; use (fn [x] ...) for the inner one");
	}
	in_fn_literal = true;
	fn_literal_arity = 0;
	unique_ptr<ParsedExpression> body;
	try {
		body = TransformForms(Args(parse_result));
	} catch (...) {
		in_fn_literal = false;
		throw;
	}
	in_fn_literal = false;
	return make_uniq<LambdaExpression>(Parameters(fn_literal_arity), std::move(body));
}

unique_ptr<ParsedExpression> CljTransformer::TransformFn(ParseResult &parse_result, idx_t arity) {
	auto &node = Unwrap(parse_result);
	if (node.type == ParseResultType::TOKEN) {
		auto params = Parameters(arity);
		auto text = node.Cast<TokenParseResult>().text;
		if (text[0] == ':') {
			auto param = make_uniq<ColumnRefExpression>(Identifier(params[0]));
			return make_uniq<LambdaExpression>(params,
			                                   Subscript(std::move(param), ConstantExpression::String(SqlName(text))));
		}
		// a symbol such as `upper` or `+` is called with the lambda's parameters
		vector<reference<ParseResult>> forms {node};
		for (auto &param : params) {
			forms.push_back(Placeholder(make_uniq<ColumnRefExpression>(Identifier(param))));
		}
		return make_uniq<LambdaExpression>(params, TransformForms(std::move(forms)));
	}
	auto result = TransformExpression(node);
	if (result->GetExpressionClass() != ExpressionClass::LAMBDA) {
		throw ParserException("Expected a function: #(...), (fn [x] ...), a keyword or a function name");
	}
	return result;
}

unique_ptr<ParsedExpression> CljTransformer::TransformThread(vector<reference<ParseResult>> &forms, bool last) {
	if (forms.size() < 2) {
		throw ParserException("(%s x forms...) needs a value to thread", last ? "->>" : "->");
	}
	auto result = TransformExpression(forms[1].get());
	for (idx_t i = 2; i < forms.size(); i++) {
		auto &step = Unwrap(forms[i].get());
		auto &value = Placeholder(std::move(result));
		vector<reference<ParseResult>> step_forms;
		if (step.type == ParseResultType::TOKEN) {
			step_forms = {step, value};
		} else if (step.Name() == "CljCall") {
			step_forms = Args(step);
			step_forms.insert(last ? step_forms.end() : step_forms.begin() + 1, value);
		} else {
			throw ParserException("A threading step is a symbol, a keyword or a call, found %s", step.Name());
		}
		result = TransformForms(std::move(step_forms));
	}
	return result;
}

unique_ptr<ParsedExpression> CljTransformer::TransformCall(ParseResult &parse_result) {
	return TransformForms(Args(parse_result));
}

unique_ptr<ParsedExpression> CljTransformer::TransformForms(vector<reference<ParseResult>> forms) {
	auto raw_head = AtomText(forms[0].get());
	auto head = StringUtil::Lower(raw_head);
	auto arg_count = forms.size() - 1;
	auto transform_args = [&](idx_t from) {
		vector<unique_ptr<ParsedExpression>> result;
		for (idx_t i = from; i < forms.size(); i++) {
			result.push_back(TransformExpression(forms[i].get()));
		}
		return result;
	};

	if (head == "->" || head == "->>") {
		return TransformThread(forms, head == "->>");
	}
	if (raw_head[0] == ':') {
		// a keyword called on a struct, map or JSON value reads that field
		if (arg_count != 1) {
			throw ParserException("(%s x) reads one field of one value", raw_head);
		}
		return Subscript(TransformExpression(forms[1].get()), TransformKey(forms[0].get()));
	}
	if (head == "get" || head == "get-in") {
		if (arg_count < 2 || arg_count > 3) {
			throw ParserException("Expected (%s x key) or (%s x key default)", head, head);
		}
		auto result = TransformExpression(forms[1].get());
		if (head == "get") {
			result = Subscript(std::move(result), TransformKey(forms[2].get()));
		} else {
			auto &path = Unwrap(forms[2].get());
			if (path.Name() != "CljVec") {
				throw ParserException("get-in takes its path as a vector, as in (get-in x [:a :b])");
			}
			for (auto &key : Args(path)) {
				result = Subscript(std::move(result), TransformKey(key.get()));
			}
		}
		if (arg_count == 3) {
			vector<unique_ptr<ParsedExpression>> children;
			children.push_back(std::move(result));
			children.push_back(TransformExpression(forms[3].get()));
			return make_uniq<OperatorExpression>(ExpressionType::OPERATOR_COALESCE, std::move(children));
		}
		return result;
	}
	if (head == "fn") {
		auto &params = Unwrap(forms[1].get());
		if (arg_count != 2 || params.Name() != "CljVec") {
			throw ParserException("Expected (fn [params] body)");
		}
		vector<string> names;
		for (auto &param : Args(params)) {
			names.push_back(SqlName(AtomText(param.get())));
		}
		if (names.empty()) {
			throw ParserException("A DuckDB lambda needs at least one parameter");
		}
		return make_uniq<LambdaExpression>(names, TransformExpression(forms[2].get()));
	}
	if (head == "map" || head == "filter" || head == "remove") {
		if (arg_count != 2) {
			throw ParserException("Expected (%s f xs) over one list", head);
		}
		auto fn = TransformFn(forms[1].get(), 1);
		if (head == "remove") {
			auto &lambda = fn->Cast<LambdaExpression>();
			lambda.RightMutable() =
			    make_uniq<OperatorExpression>(ExpressionType::OPERATOR_NOT, std::move(lambda.RightMutable()));
		}
		vector<unique_ptr<ParsedExpression>> children;
		children.push_back(TransformExpression(forms[2].get()));
		children.push_back(std::move(fn));
		return make_uniq<FunctionExpression>(Identifier(head == "map" ? "list_transform" : "list_filter"),
		                                     std::move(children));
	}
	if (head == "reduce") {
		if (arg_count != 2 && arg_count != 3) {
			throw ParserException("Expected (reduce f xs) or (reduce f init xs)");
		}
		vector<unique_ptr<ParsedExpression>> children;
		children.push_back(TransformExpression(forms[arg_count].get()));
		children.push_back(TransformFn(forms[1].get(), 2));
		if (arg_count == 3) {
			children.push_back(TransformExpression(forms[2].get()));
		}
		return make_uniq<FunctionExpression>(Identifier("list_reduce"), std::move(children));
	}
	if (head == "zipmap") {
		return make_uniq<FunctionExpression>(Identifier("map"), transform_args(1));
	}
	if (head == "cast" || head == "try-cast") {
		if (arg_count != 2) {
			throw ParserException("Expected (%s x type), as in (%s price :double)", head, head);
		}
		return make_uniq<CastExpression>(CastType(forms[2].get()), TransformExpression(forms[1].get()),
		                                 head == "try-cast");
	}
	if (head == "from-json") {
		if (arg_count != 2) {
			throw ParserException("Expected (from-json x shape), as in (from-json payload {:id :int})");
		}
		vector<unique_ptr<ParsedExpression>> children;
		children.push_back(TransformExpression(forms[1].get()));
		children.push_back(ConstantExpression::String(JsonShape(forms[2].get())));
		return make_uniq<FunctionExpression>(Identifier("from_json"), std::move(children));
	}
	auto comparison = ComparisonType(head);
	if (comparison) {
		if (arg_count < 2) {
			throw ParserException("(%s ...) needs at least two arguments", head);
		}
		auto args = transform_args(1);
		vector<unique_ptr<ParsedExpression>> pairs;
		for (idx_t i = 0; i + 1 < args.size(); i++) {
			auto left = i + 2 < args.size() ? args[i]->Copy() : std::move(args[i]);
			auto right = i + 2 < args.size() ? args[i + 1]->Copy() : std::move(args[i + 1]);
			pairs.push_back(make_uniq<ComparisonExpression>(*comparison, std::move(left), std::move(right)));
		}
		return Conjunction(ExpressionType::CONJUNCTION_AND, std::move(pairs));
	}
	if (head == "and" || head == "or") {
		auto type = head == "and" ? ExpressionType::CONJUNCTION_AND : ExpressionType::CONJUNCTION_OR;
		return Conjunction(type, transform_args(1));
	}
	if (head == "not") {
		return make_uniq<OperatorExpression>(ExpressionType::OPERATOR_NOT, TransformExpression(forms[1].get()));
	}
	if (head == "nil?" || head == "some?") {
		auto type = head == "nil?" ? ExpressionType::OPERATOR_IS_NULL : ExpressionType::OPERATOR_IS_NOT_NULL;
		return make_uniq<OperatorExpression>(type, TransformExpression(forms[1].get()));
	}
	if (head == "in" || head == "not-in") {
		vector<unique_ptr<ParsedExpression>> children;
		children.push_back(TransformExpression(forms[1].get()));
		for (auto &element : TransformVector(forms[2].get())) {
			children.push_back(std::move(element));
		}
		auto type = head == "in" ? ExpressionType::COMPARE_IN : ExpressionType::COMPARE_NOT_IN;
		return make_uniq<OperatorExpression>(type, std::move(children));
	}
	if (head == "+" || head == "-" || head == "*" || head == "/" || head == "%" || head == "mod") {
		return FoldOperator(head == "mod" ? "%" : head, transform_args(1));
	}
	if (head == "like" || head == "ilike") {
		return Operator(head == "like" ? "~~" : "~~*", transform_args(1));
	}
	if (head == "if" || head == "cond") {
		auto result = make_uniq<CaseExpression>();
		auto args = transform_args(1);
		idx_t i = 0;
		for (; i + 1 < args.size(); i += 2) {
			auto is_else = head == "cond" && AtomTextOrEmpty(forms[i + 1].get()) == ":else";
			if (is_else) {
				result->ElseMutable() = std::move(args[i + 1]);
				i += 2;
				break;
			}
			CaseCheck check;
			check.when_expr = std::move(args[i]);
			check.then_expr = std::move(args[i + 1]);
			result->CaseChecksMutable().push_back(std::move(check));
		}
		if (i < args.size()) {
			result->ElseMutable() = std::move(args[i]);
		}
		if (!result->ElseMutable()) {
			result->ElseMutable() = make_uniq<ConstantExpression>(Literal::Null());
		}
		return std::move(result);
	}
	if (head == "count" && arg_count == 0) {
		return make_uniq<FunctionExpression>(Identifier("count_star"), vector<unique_ptr<ParsedExpression>>());
	}
	if (head == "count-distinct") {
		return make_uniq<FunctionExpression>(Identifier("count"), transform_args(1), nullptr, nullptr, true);
	}
	if (head == "str") {
		return make_uniq<FunctionExpression>(Identifier("concat"), transform_args(1));
	}
	return make_uniq<FunctionExpression>(QualifiedFromSymbol(head), transform_args(1));
}

unique_ptr<ParsedExpression> CljTransformer::TransformExpression(ParseResult &parse_result) {
	auto &node = Unwrap(parse_result);
	if (node.type == ParseResultType::TOKEN) {
		return TransformAtom(node.Cast<TokenParseResult>().text);
	}
	if (node.Name() == "CljCall") {
		return TransformCall(node);
	}
	if (node.Name() == "CljSetCall") {
		// `(#{a b} x)` tests membership, like calling a set in Clojure
		auto forms = Args(node);
		vector<unique_ptr<ParsedExpression>> children;
		children.push_back(TransformExpression(forms[1].get()));
		for (auto &element : TransformVector(forms[0].get())) {
			children.push_back(std::move(element));
		}
		return make_uniq<OperatorExpression>(ExpressionType::COMPARE_IN, std::move(children));
	}
	if (node.Name() == "CljVec") {
		return make_uniq<FunctionExpression>(Identifier("list_value"), TransformVector(node));
	}
	if (node.Name() == "CljMap") {
		return TransformMap(node);
	}
	if (node.Name() == "CljFnLiteral") {
		return TransformFnLiteral(node);
	}
	if (node.Name() == "CljSet") {
		throw ParserException("A set #{...} is only allowed as a membership test: (#{...} x) or (in x #{...})");
	}
	throw ParserException("Expected an expression, found %s", node.Name());
}

//===--------------------------------------------------------------------===//
// Relations
//===--------------------------------------------------------------------===//
static unique_ptr<SelectNode> SelectStarFrom(unique_ptr<TableRef> ref) {
	auto node = make_uniq<SelectNode>();
	node->select_list.push_back(make_uniq<StarExpression>());
	node->from_table = std::move(ref);
	return node;
}

static unique_ptr<SelectStatement> ToStatement(unique_ptr<QueryNode> node) {
	auto statement = make_uniq<SelectStatement>();
	statement->node = std::move(node);
	return statement;
}

bool CljTransformer::IsStarOnly(const SelectNode &node) {
	if (node.select_list.size() != 1 || node.select_list[0]->GetExpressionClass() != ExpressionClass::STAR) {
		return false;
	}
	auto &star = node.select_list[0]->Cast<StarExpression>();
	return star.ExcludeList().empty() && star.ReplaceList().empty() && star.RenameList().empty() && !star.Expression() &&
	       !star.IsColumns();
}

bool CljTransformer::IsPlain(const SelectNode &node) {
	return IsStarOnly(node) && node.groups.group_expressions.empty() && !node.having && !node.qualify &&
	       node.modifiers.empty() && !node.sample;
}

void CljTransformer::Wrap(CljRel &rel) {
	auto keep_alias = IsStarOnly(*rel.node);
	auto alias = keep_alias ? rel.alias : string();
	auto subquery = make_uniq<SubqueryRef>(ToStatement(std::move(rel.node)), Identifier(alias));
	rel.node = SelectStarFrom(std::move(subquery));
	rel.alias = alias;
}

static bool IsRelationRule(const string &name) {
	return name == "CljThread" || name == "CljFrom" || name == "CljLet";
}

unique_ptr<TableRef> CljTransformer::TransformSource(ParseResult &parse_result) {
	auto &node = Unwrap(parse_result);
	if (node.type == ParseResultType::TOKEN) {
		auto text = node.Cast<TokenParseResult>().text;
		if (text[0] == '"' || text[0] == '\'') {
			// a file path: DuckDB's replacement scans resolve it like a table name
			auto ref = make_uniq<BaseTableRef>();
			ref->SetTable(Identifier(UnescapeString(text)));
			return std::move(ref);
		}
		auto parts = SplitQualified(text);
		if (parts.size() == 1 && table_params.count(parts[0])) {
			auto ref = make_uniq<TableFunctionRef>();
			vector<unique_ptr<ParsedExpression>> args;
			args.push_back(make_uniq<ColumnRefExpression>(Identifier(parts[0])));
			ref->function = make_uniq<FunctionExpression>(Identifier("query_table"), std::move(args));
			return std::move(ref);
		}
		auto ref = make_uniq<BaseTableRef>();
		if (parts.size() == 1) {
			ref->SetTable(Identifier(parts[0]));
		} else {
			ref->SetQualifiedName(Identifier(), Identifier(parts[parts.size() - 2]), Identifier(parts.back()));
		}
		return std::move(ref);
	}
	if (IsRelationRule(node.Name())) {
		auto rel = TransformRelation(node);
		return make_uniq<SubqueryRef>(ToStatement(std::move(rel.node)), Identifier(rel.alias));
	}
	if (node.Name() == "CljCall") {
		auto ref = make_uniq<TableFunctionRef>();
		ref->function = TransformCall(node);
		auto forms = Args(node);
		auto &last = Unwrap(forms.back().get());
		if (forms.size() > 1 && last.type != ParseResultType::TOKEN && last.Name() == "CljMap") {
			// an options map at the end supplies named parameters, so (read-csv "f" {:delim ";"}) passes delim := ';'
			// the table function binder reads a parameter's name from the alias of its value
			auto &args = ref->function->Cast<FunctionExpression>().GetArgumentsMutable();
			auto options = std::move(args.back().GetExpressionMutable());
			args.pop_back();
			for (auto &option : options->Cast<FunctionExpression>().GetArgumentsMutable()) {
				auto value = std::move(option.GetExpressionMutable());
				value->SetAlias(option.GetName());
				args.emplace_back(std::move(value));
			}
		}
		return std::move(ref);
	}
	if (node.Name() == "CljRows") {
		auto ref = make_uniq<ExpressionListRef>();
		ref->alias = Identifier("valueslist");
		for (auto &row : Args(node)) {
			ref->values.push_back(TransformVector(row.get()));
			auto width = ref->values[0].size();
			if (ref->values.back().size() != width) {
				throw ParserException("Inline rows must all have %d values, found a row with %d", width,
				                      ref->values.back().size());
			}
		}
		return std::move(ref);
	}
	throw ParserException("Cannot read from a %s form", node.Name());
}

CljRel CljTransformer::TransformRelation(ParseResult &parse_result) {
	auto &node = Unwrap(parse_result);
	auto args = Args(node);
	auto &name = node.Name();
	if (name == "CljFrom") {
		CljRel rel;
		auto ref = TransformSource(args[0].get());
		if (args.size() > 1) {
			auto as = Args(args[1].get());
			rel.alias = SqlName(AtomText(as[0].get()));
			ref->alias = Identifier(rel.alias);
			if (as.size() > 1) {
				// `:as t [a b]` renames the first columns in order, like SQL's `AS t(a, b)`
				auto &names = ref->type == TableReferenceType::EXPRESSION_LIST
				                  ? ref->Cast<ExpressionListRef>().expected_names
				                  : ref->column_name_alias;
				for (auto &column : Args(as[1].get())) {
					names.emplace_back(SqlName(AtomText(column.get())));
				}
				if (ref->type == TableReferenceType::EXPRESSION_LIST) {
					// a VALUES list needs every name; unnamed columns keep DuckDB's default `colN`
					auto width = ref->Cast<ExpressionListRef>().values[0].size();
					for (idx_t i = names.size(); i < width; i++) {
						names.emplace_back("col" + to_string(i));
					}
				}
			}
		} else if (ref->type == TableReferenceType::BASE_TABLE) {
			rel.alias = ref->Cast<BaseTableRef>().Table().GetIdentifierName();
		}
		rel.node = SelectStarFrom(std::move(ref));
		return rel;
	}
	if (name == "CljThread") {
		auto rel = TransformRelation(args[0].get());
		for (idx_t i = 1; i < args.size(); i++) {
			auto &stage = Unwrap(args[i].get());
			auto &modules = CljStageModules();
			bool applied = false;
			for (auto &module : modules) {
				if (module.rule_name == stage.Name()) {
					module.apply(*this, stage, rel);
					applied = true;
					break;
				}
			}
			if (!applied) {
				throw InternalException("No stage module handles rule %s", stage.Name());
			}
		}
		return rel;
	}
	if (name == "CljLet") {
		CommonTableExpressionMap cte_map;
		for (idx_t i = 0; i + 1 < args.size(); i++) {
			auto binding = Args(args[i].get());
			auto cte_name = SqlName(AtomText(binding[0].get()));
			auto cte = make_uniq<CommonTableExpressionInfo>();
			cte->query_node = TransformRelation(binding[1].get()).node;
			cte_map.map.insert(Identifier(cte_name), std::move(cte));
		}
		auto body = TransformRelation(args.back().get());
		for (auto &entry : body.node->cte_map.map) {
			cte_map.map.insert(entry.first, std::move(entry.second));
		}
		body.node->cte_map = std::move(cte_map);
		return body;
	}
	throw ParserException("Expected a relation (from / -> / let), found %s", name);
}

//===--------------------------------------------------------------------===//
// Statements
//===--------------------------------------------------------------------===//
unique_ptr<SQLStatement> CljTransformer::TransformStatement(ParseResult &parse_result) {
	auto &node = Unwrap(parse_result);
	auto args = Args(node);
	auto &name = node.Name();
	if (name == "CljDef") {
		auto info = make_uniq<CreateViewInfo>();
		info->SetQualifiedName(QualifiedFromSymbol(AtomText(args[0].get())));
		info->query = ToStatement(TransformRelation(args[1].get()).node);
		info->on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;
		auto result = make_uniq<CreateStatement>();
		result->info = std::move(info);
		return std::move(result);
	}
	if (name == "CljDefmacro") {
		// the tokenizer has recorded and expanded the macro; the statement reports its name
		auto rows = make_uniq<ExpressionListRef>();
		rows->alias = Identifier("defmacro");
		rows->expected_names.emplace_back("defined_macro");
		vector<unique_ptr<ParsedExpression>> row;
		row.push_back(ConstantExpression::String(AtomText(args[0].get())));
		rows->values.push_back(std::move(row));
		return ToStatement(SelectStarFrom(std::move(rows)));
	}
	if (name == "CljDefn") {
		vector<string> params;
		for (auto &param : Args(args[1].get())) {
			params.push_back(SqlName(AtomText(param.get())));
		}
		auto &body = Unwrap(args[2].get());
		unique_ptr<MacroFunction> macro;
		if (IsRelationRule(body.Name())) {
			table_params.insert(params.begin(), params.end());
			auto table_macro = make_uniq<TableMacroFunction>();
			table_macro->query_node = TransformRelation(body).node;
			table_params.clear();
			macro = std::move(table_macro);
		} else {
			auto scalar_macro = make_uniq<ScalarMacroFunction>();
			scalar_macro->expression = TransformExpression(body);
			macro = std::move(scalar_macro);
		}
		for (auto &param : params) {
			macro->parameters.push_back(make_uniq<ColumnRefExpression>(Identifier(param)));
			macro->types.push_back(LogicalType::UNKNOWN);
		}
		auto is_table = macro->type == MacroType::TABLE_MACRO;
		auto info = make_uniq<CreateMacroInfo>(is_table ? CatalogType::TABLE_MACRO_ENTRY : CatalogType::MACRO_ENTRY);
		info->SetQualifiedName(QualifiedFromSymbol(AtomText(args[0].get())));
		info->on_conflict = OnCreateConflict::REPLACE_ON_CONFLICT;
		info->macros.push_back(std::move(macro));
		auto result = make_uniq<CreateStatement>();
		result->info = std::move(info);
		return std::move(result);
	}
	if (name == "CljExplain") {
		auto select = ToStatement(TransformRelation(args[0].get()).node);
		return make_uniq<ExplainStatement>(std::move(select));
	}
	return ToStatement(TransformRelation(node).node);
}

//===--------------------------------------------------------------------===//
// Stage modules
//===--------------------------------------------------------------------===//
vector<CljStageModule> &CljStageModules() {
	static vector<CljStageModule> modules;
	return modules;
}

void RegisterCljStage(CljStageModule module) {
	auto &modules = CljStageModules();
	for (auto &existing : modules) {
		if (existing.rule_name == module.rule_name) {
			existing = std::move(module);
			return;
		}
	}
	modules.push_back(std::move(module));
}

static bool HasModifier(const SelectNode &node, ResultModifierType type) {
	for (auto &modifier : node.modifiers) {
		if (modifier->type == type) {
			return true;
		}
	}
	return false;
}

static void ApplyWhere(CljTransformer &clj, ParseResult &stage, CljRel &rel) {
	auto predicate = clj.TransformExpression(CljTransformer::Args(stage)[0].get());
	if (!CljTransformer::IsPlain(*rel.node)) {
		CljTransformer::Wrap(rel);
	}
	auto &node = *rel.node;
	if (node.where_clause) {
		node.where_clause = make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND,
		                                                      std::move(node.where_clause), std::move(predicate));
	} else {
		node.where_clause = std::move(predicate);
	}
}

static void ApplySelect(CljTransformer &clj, ParseResult &stage, CljRel &rel) {
	vector<unique_ptr<ParsedExpression>> items;
	for (auto &arg : CljTransformer::Args(stage)) {
		auto &item = CljTransformer::Unwrap(arg.get());
		if (item.Name() == "CljBindings") {
			for (auto &expression : clj.TransformBindings(item)) {
				items.push_back(std::move(expression));
			}
		} else {
			items.push_back(clj.TransformExpression(item));
		}
	}
	auto &node = *rel.node;
	// a projection commutes with ORDER BY and LIMIT, so only grouping or DISTINCT force a subquery
	auto mergeable = CljTransformer::IsStarOnly(node) && node.groups.group_expressions.empty() && !node.having &&
	                 !HasModifier(node, ResultModifierType::DISTINCT_MODIFIER);
	if (!mergeable) {
		CljTransformer::Wrap(rel);
	}
	rel.node->select_list = std::move(items);
}

static void ApplyAggregate(CljTransformer &clj, ParseResult &stage, CljRel &rel) {
	auto args = CljTransformer::Args(stage);
	auto groups = clj.TransformVector(args[0].get());
	vector<unique_ptr<ParsedExpression>> aggregates;
	if (args.size() > 1) {
		aggregates = clj.TransformBindings(args[1].get());
	}
	if (!CljTransformer::IsPlain(*rel.node)) {
		CljTransformer::Wrap(rel);
	}
	auto &node = *rel.node;
	node.select_list.clear();
	GroupingSet grouping_set;
	for (idx_t i = 0; i < groups.size(); i++) {
		node.select_list.push_back(groups[i]->Copy());
		node.groups.group_expressions.push_back(std::move(groups[i]));
		grouping_set.insert(ProjectionIndex(i));
	}
	if (!groups.empty()) {
		node.groups.grouping_sets.push_back(std::move(grouping_set));
	}
	for (auto &aggregate : aggregates) {
		node.select_list.push_back(std::move(aggregate));
	}
	rel.alias.clear();
}

static OrderByNode TransformOrderItem(CljTransformer &clj, ParseResult &parse_result) {
	auto &item = CljTransformer::Unwrap(parse_result);
	if (item.Name() == "CljOrderDesc" || item.Name() == "CljOrderAsc") {
		auto type = item.Name() == "CljOrderDesc" ? OrderType::DESCENDING : OrderType::ASCENDING;
		return OrderByNode(type, OrderByNullType::ORDER_DEFAULT,
		                   clj.TransformExpression(CljTransformer::Args(item)[0].get()));
	}
	return OrderByNode(OrderType::ORDER_DEFAULT, OrderByNullType::ORDER_DEFAULT, clj.TransformExpression(item));
}

static void ApplyOrderBy(CljTransformer &clj, ParseResult &stage, CljRel &rel) {
	auto modifier = make_uniq<OrderModifier>();
	for (auto &arg : CljTransformer::Args(stage)) {
		modifier->orders.push_back(TransformOrderItem(clj, arg.get()));
	}
	if (!rel.node->modifiers.empty()) {
		CljTransformer::Wrap(rel);
	}
	rel.node->modifiers.push_back(std::move(modifier));
}

//! Functions that get the stage's window when they appear inside a larger window expression.
static bool IsWindowedFunction(const string &name) {
	static const unordered_set<string> NAMES {
	    "row_number", "rank",   "dense_rank", "percent_rank", "cume_dist", "ntile",   "lag",      "lead",
	    "first_value", "last_value", "nth_value", "sum",      "avg",       "mean",    "min",      "max",
	    "count",      "count_star", "median",   "mode",       "stddev",    "variance", "string_agg", "list",
	    "arg_min",    "arg_max",    "any_value", "first",     "last",      "bool_and", "bool_or",   "product"};
	return NAMES.count(name) > 0;
}

static bool ContainsWindowedFunction(const ParsedExpression &expr) {
	bool found = false;
	ParsedExpressionIterator::EnumerateChildren(expr, [&](const ParsedExpression &child) {
		if (child.GetExpressionClass() == ExpressionClass::FUNCTION &&
		    IsWindowedFunction(StringUtil::Lower(child.Cast<FunctionExpression>().GetQualifiedName().Name().GetIdentifierName()))) {
			found = true;
		}
		found = found || ContainsWindowedFunction(child);
	});
	return found;
}

//! Gives the stage's window to the known window and aggregate functions in `expr`. A top-level call to any other
//! function, such as a user-defined aggregate, gets the window only when nothing inside it does.
static unique_ptr<ParsedExpression> Windowed(unique_ptr<ParsedExpression> expr, const vector<unique_ptr<ParsedExpression>> &partitions,
                                             const vector<OrderByNode> &orders, bool top) {
	if (expr->GetExpressionClass() == ExpressionClass::FUNCTION) {
		auto &function = expr->Cast<FunctionExpression>();
		auto name = StringUtil::Lower(function.GetQualifiedName().Name().GetIdentifierName());
		if (!function.IsOperator() && (IsWindowedFunction(name) || (top && !ContainsWindowedFunction(*expr)))) {
			auto window = make_uniq<WindowExpression>(string(), string(), string());
			window->SetFunctionName(name == "first" || name == "last" ? name + "_value" : name);
			for (auto &arg : function.GetArgumentsMutable()) {
				window->GetArgumentsMutable().push_back(std::move(arg));
			}
			window->DistinctMutable() = function.Distinct();
			for (auto &partition : partitions) {
				window->PartitionsMutable().push_back(partition->Copy());
			}
			for (auto &order : orders) {
				window->OrderByMutable().emplace_back(order.type, order.null_order, order.expression->Copy());
			}
			window->WindowStartMutable() = WindowBoundary::UNBOUNDED_PRECEDING;
			window->WindowEndMutable() = WindowBoundary::CURRENT_ROW_RANGE;
			window->SetAlias(expr->GetAlias());
			return std::move(window);
		}
	}
	ParsedExpressionIterator::EnumerateChildren(*expr, [&](unique_ptr<ParsedExpression> &child) {
		child = Windowed(std::move(child), partitions, orders, false);
	});
	return expr;
}

static void ApplyWindow(CljTransformer &clj, ParseResult &stage, CljRel &rel) {
	auto args = CljTransformer::Args(stage);
	auto partitions = clj.TransformVector(args[0].get());
	vector<OrderByNode> orders;
	for (auto &item : CljTransformer::Args(args[1].get())) {
		orders.push_back(TransformOrderItem(clj, item.get()));
	}
	if (!CljTransformer::IsPlain(*rel.node)) {
		CljTransformer::Wrap(rel);
	}
	for (auto &item : clj.TransformBindings(args[2].get())) {
		rel.node->select_list.push_back(Windowed(std::move(item), partitions, orders, true));
	}
}

static void ApplyLimit(CljTransformer &clj, ParseResult &stage, CljRel &rel) {
	auto args = CljTransformer::Args(stage);
	auto modifier = make_uniq<LimitModifier>();
	modifier->limit = clj.TransformExpression(args[0].get());
	if (args.size() > 1) {
		modifier->offset = clj.TransformExpression(args[1].get());
	}
	if (HasModifier(*rel.node, ResultModifierType::LIMIT_MODIFIER)) {
		CljTransformer::Wrap(rel);
	}
	rel.node->modifiers.push_back(std::move(modifier));
}

static void ApplyDistinct(CljTransformer &, ParseResult &, CljRel &rel) {
	if (!rel.node->modifiers.empty()) {
		CljTransformer::Wrap(rel);
	}
	rel.node->modifiers.push_back(make_uniq<DistinctModifier>());
}

static void ApplyJoin(CljTransformer &clj, ParseResult &stage, CljRel &rel) {
	auto args = CljTransformer::Args(stage);
	auto kind = StringUtil::Lower(FirstKeyword(args[0].get()));
	auto join = make_uniq<JoinRef>(kind == "cross-join" ? JoinRefType::CROSS : JoinRefType::REGULAR);
	join->type = kind == "left-join"    ? JoinType::LEFT
	             : kind == "right-join" ? JoinType::RIGHT
	             : kind == "full-join"  ? JoinType::OUTER
	                                    : JoinType::INNER;

	auto right = clj.TransformRelation(args[1].get());
	if (CljTransformer::IsPlain(*right.node) && !right.node->where_clause && right.node->cte_map.map.empty()) {
		join->right = std::move(right.node->from_table);
	} else {
		join->right = make_uniq<SubqueryRef>(ToStatement(std::move(right.node)), Identifier(right.alias));
	}
	if (args.size() > 2) {
		join->condition = clj.TransformExpression(args[2].get());
	} else if (kind != "cross-join") {
		throw ParserException("(%s relation condition) needs a join condition", kind);
	}

	// a filter on the left input can stay in WHERE for joins that keep every left row as-is
	auto keeps_left_filter = join->type == JoinType::INNER || join->type == JoinType::LEFT;
	if (!CljTransformer::IsPlain(*rel.node) || (rel.node->where_clause && !keeps_left_filter)) {
		CljTransformer::Wrap(rel);
	}
	join->left = std::move(rel.node->from_table);
	rel.node->from_table = std::move(join);
}

static void ApplyUserStage(CljTransformer &clj, ParseResult &stage, CljRel &rel) {
	static std::atomic<idx_t> counter {0};
	auto args = CljTransformer::Args(stage);
	auto function_name = CljTransformer::AtomText(args[0].get());
	static const unordered_set<string> BUILTIN_STAGES {"where",    "select",   "aggregate", "order-by",  "limit",
	                                                   "distinct", "join",     "left-join", "right-join", "full-join",
	                                                   "cross-join", "window"};
	if (BUILTIN_STAGES.count(StringUtil::Lower(function_name))) {
		throw ParserException("Malformed (%s ...) stage", function_name);
	}
	auto cte_name = "__cljq_" + to_string(++counter);

	vector<unique_ptr<ParsedExpression>> call_args;
	call_args.push_back(ConstantExpression::String(cte_name));
	for (idx_t i = 1; i < args.size(); i++) {
		call_args.push_back(clj.TransformExpression(args[i].get()));
	}
	auto function_ref = make_uniq<TableFunctionRef>();
	function_ref->function =
	    make_uniq<FunctionExpression>(QualifiedFromSymbol(function_name), std::move(call_args));

	auto cte = make_uniq<CommonTableExpressionInfo>();
	cte->query_node = std::move(rel.node);
	rel.node = SelectStarFrom(std::move(function_ref));
	rel.node->cte_map.map.insert(Identifier(cte_name), std::move(cte));
	rel.alias.clear();
}

void RegisterCoreStages() {
	RegisterCljStage({"CljWhere", {"CljWhere <- '(' 'where' CljExpr ')'"}, ApplyWhere});
	RegisterCljStage({"CljSelect",
	                  {"CljSelect <- '(' 'select' CljSelectItem+ ')'", "CljSelectItem <- CljBindings / CljExpr"},
	                  ApplySelect});
	RegisterCljStage({"CljAggregate", {"CljAggregate <- '(' 'aggregate' CljVec CljBindings? ')'"}, ApplyAggregate});
	RegisterCljStage({"CljOrderBy",
	                  {"CljOrderBy <- '(' 'order-by' CljOrderItem+ ')'",
	                   "CljOrderItem <- CljOrderDesc / CljOrderAsc / CljExpr",
	                   "CljOrderDesc <- '(' 'desc' CljExpr ')'", "CljOrderAsc <- '(' 'asc' CljExpr ')'"},
	                  ApplyOrderBy});
	RegisterCljStage({"CljWindow",
	                  {"CljWindow <- '(' 'window' CljVec CljWindowOrder CljBindings ')'",
	                   "CljWindowOrder <- '[' CljOrderItem* ']'"},
	                  ApplyWindow});
	RegisterCljStage({"CljLimit", {"CljLimit <- '(' 'limit' CljExpr CljExpr? ')'"}, ApplyLimit});
	RegisterCljStage({"CljDistinct", {"CljDistinct <- '(' 'distinct' ')'"}, ApplyDistinct});
	RegisterCljStage({"CljJoin",
	                  {"CljJoin <- '(' CljJoinKind CljRelation CljExpr? ')'",
	                   "CljJoinKind <- 'join' / 'left-join' / 'right-join' / 'full-join' / 'cross-join'"},
	                  ApplyJoin});
	// last, so it only sees forms no built-in stage matched
	RegisterCljStage({"CljUserStage", {}, ApplyUserStage});
}

} // namespace duckdb
