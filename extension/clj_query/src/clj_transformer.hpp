#pragma once

#include "duckdb/common/common.hpp"
#include "duckdb/common/unordered_set.hpp"
#include "duckdb/parser/peg/transformer/parse_result.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/sql_statement.hpp"

#include <functional>

namespace duckdb {

//! A relation under construction; `alias` is the name its columns can still be qualified with.
struct CljRel {
	unique_ptr<SelectNode> node;
	string alias;
};

class CljTransformer;

using clj_stage_apply_t = std::function<void(CljTransformer &, ParseResult &, CljRel &)>;

//! A pipeline stage contributed to the grammar as one alternative of `CljStage`.
struct CljStageModule {
	string rule_name;
	vector<string> rules;
	clj_stage_apply_t apply;
};

vector<CljStageModule> &CljStageModules();
void RegisterCljStage(CljStageModule module);
void RegisterCoreStages();

//! Turns a matched `CljStatement` parse tree into DuckDB statements, expressions and query nodes.
class CljTransformer {
public:
	unique_ptr<SQLStatement> TransformStatement(ParseResult &parse_result);

	CljRel TransformRelation(ParseResult &parse_result);
	unique_ptr<ParsedExpression> TransformExpression(ParseResult &parse_result);
	unique_ptr<TableRef> TransformSource(ParseResult &parse_result);

	//! Expressions of a `[...]` vector form.
	vector<unique_ptr<ParsedExpression>> TransformVector(ParseResult &parse_result);
	//! Expressions of a `[name expr ...]` binding vector, each carrying its name as alias.
	vector<unique_ptr<ParsedExpression>> TransformBindings(ParseResult &parse_result);

	//! Moves the relation into a subquery so the next stage starts from a plain `SELECT *`.
	static void Wrap(CljRel &rel);
	static bool IsStarOnly(const SelectNode &node);
	//! True for `SELECT * FROM ... [WHERE ...]` with no grouping or modifiers.
	static bool IsPlain(const SelectNode &node);

	static ParseResult &Unwrap(ParseResult &parse_result);
	static vector<reference<ParseResult>> Args(ParseResult &parse_result);
	static string AtomText(ParseResult &parse_result);
	static string SqlName(const string &symbol);

private:
	unique_ptr<ParsedExpression> TransformAtom(const string &text);
	unique_ptr<ParsedExpression> TransformCall(ParseResult &parse_result);
	//! Transforms a call given as its head followed by its argument forms.
	unique_ptr<ParsedExpression> TransformForms(vector<reference<ParseResult>> forms);
	unique_ptr<ParsedExpression> TransformThread(vector<reference<ParseResult>> &forms, bool last);
	//! Returns an atom that transforms to `expr`, so an already-built expression can fill an argument slot.
	ParseResult &Placeholder(unique_ptr<ParsedExpression> expr);
	unique_ptr<ParsedExpression> TransformKey(ParseResult &parse_result);
	unique_ptr<ParsedExpression> TransformMap(ParseResult &parse_result);
	unique_ptr<ParsedExpression> TransformFnLiteral(ParseResult &parse_result);
	//! Transforms the function argument of `map`, `filter` or `reduce` into a lambda taking `arity` parameters.
	unique_ptr<ParsedExpression> TransformFn(ParseResult &parse_result, idx_t arity);

	unordered_set<string> table_params;
	vector<unique_ptr<ParseResult>> placeholder_nodes;
	vector<unique_ptr<ParsedExpression>> placeholder_exprs;
	//! Set while transforming the body of a `#(...)` literal, where `%` and `%N` name its parameters.
	bool in_fn_literal = false;
	idx_t fn_literal_arity = 0;
};

} // namespace duckdb
