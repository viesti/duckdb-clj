#include "duckdb.hpp"
#include "duckdb/main/config.hpp"
#include "duckdb/main/extension/extension_loader.hpp"
#include "duckdb/parser/peg/dialect_extension.hpp"
#include "duckdb/parser/peg/parsed_grammar.hpp"
#include "duckdb/parser/peg/matcher.hpp"
#include "duckdb/parser/peg/transformer/peg_transformer.hpp"

#include "clj_tokenizer.hpp"
#include "clj_transformer.hpp"

namespace duckdb {

//! Matches one non-bracket token and keeps its raw text, so the transformer can tell
//! symbols, :keywords, "strings" and numbers apart.
class CljAtomMatcher : public AtomicMatcher {
public:
	CljAtomMatcher() : AtomicMatcher(MatcherType::CUSTOM) {
	}

	MatcherResult MatchAtomic(MatchState &state) const override {
		auto current = state.token_iterator.Current();
		if (!current) {
			return MatcherResult::Failure();
		}
		switch (current->type) {
		case TokenType::IDENTIFIER:
		case TokenType::KEYWORD:
		case TokenType::STRING_LITERAL:
		case TokenType::NUMBER_LITERAL:
		case TokenType::OPERATOR:
			break;
		default:
			return MatcherResult::Failure();
		}
		auto &text = current->text;
		if (text.size() == 1 && (text[0] == '(' || text[0] == ')' || text[0] == '[' || text[0] == ']' ||
		                         text[0] == '{' || text[0] == '}')) {
			return MatcherResult::Failure();
		}
		auto result_text = text;
		auto offset = current->offset;
		auto length = current->length;
		state.token_iterator.Advance();
		state.UpdateMaxTokenIndex();
		return state.AllocateParseResult<TokenParseResult>(std::move(result_text), offset, length);
	}

	SuggestionType AddSuggestionInternal(MatchState &state) const override {
		return SuggestionType::MANDATORY;
	}

	string ToString() const override {
		return "CljAtom";
	}
};

static arena_ptr<TransformResultValue> FinalizeCljStatement(PEGTransformer &transformer, ParseResult &parse_result) {
	CljTransformer clj;
	auto statement = clj.TransformStatement(parse_result);
	return transformer.MakeResult<unique_ptr<SQLStatement>>(std::move(statement));
}

static arena_ptr<TransformProcess> StartCljStatement(PEGTransformer &transformer, ParseResult &parse_result) {
	return transformer.MakeProcess<FinalizeTransformProcess>(transformer, parse_result, FinalizeCljStatement);
}

//! Rules shared by every form: statements, relations, sources and expressions.
static const char *const CORE_RULES[] = {
    "CljDef <- '(' 'def' CljAtom CljRelation ')'",
    "CljDefn <- '(' 'defn' CljAtom CljParams CljBody ')'",
    "CljDefmacro <- '(' 'defmacro' CljAtom CljParams CljExpr ')'",
    "CljParams <- '[' CljAtom* ']'",
    "CljBody <- CljRelation / CljExpr",
    "CljExplain <- '(' 'explain' CljRelation ')'",
    "CljRelation <- CljThread / CljFrom / CljLet",
    "CljThread <- '(' '->' CljRelation CljStage* ')'",
    "CljFrom <- '(' 'from' CljSource CljAs? ')'",
    "CljAs <- ':as' CljAtom CljColumns?",
    "CljColumns <- '[' CljAtom* ']'",
    "CljSource <- CljRelation / CljCall / CljRows / CljAtom",
    "CljRows <- '[' CljVec+ ']'",
    "CljLet <- '(' 'let' '[' CljBinding* ']' CljRelation ')'",
    "CljBinding <- CljAtom CljRelation",
    "CljUserStage <- ('(' CljAtom CljExpr* ')') / CljAtom",
    "CljStage <- CljUserStage",
    "CljExpr <- CljSetCall / CljCall / CljFnLiteral / CljVec / CljSet / CljMap / CljAtom",
    "CljFnLiteral <- '#(' CljAtom CljExpr* ')'",
    "CljMap <- '{' CljExpr* '}'",
    "CljSet <- '#{' CljExpr* '}'",
    "CljSetCall <- '(' CljSet CljExpr ')'",
    "CljCall <- '(' CljAtom CljExpr* ')'",
    "CljVec <- '[' CljExpr* ']'",
    "CljBindings <- '[' CljAliasPair+ ']'",
    "CljAliasPair <- CljAtom CljExpr",
    "CljAtom <- Identifier",
};

class CljDialect final : public DialectExtension {
public:
	CljDialect() : DialectExtension("clojure") {
	}

	void ApplyGrammarChanges(GrammarChangesInput &input) override {
		auto &grammar = input.parsed_grammar;
		for (auto rule : CORE_RULES) {
			grammar.AddRule(rule);
		}
		grammar.AddTerminalRuleOverride(
		    "CljAtom", [](const PEGKeywordHelper &) -> unique_ptr<Matcher> { return make_uniq<CljAtomMatcher>(); });
		// each stage module contributes its own rules and becomes one alternative of CljStage
		auto &modules = CljStageModules();
		for (idx_t i = modules.size(); i > 0; i--) {
			auto &module = modules[i - 1];
			if (module.rules.empty()) {
				continue;
			}
			for (auto &rule : module.rules) {
				grammar.AddRule(rule);
			}
			grammar.PrependChoice("CljStage", module.rule_name);
		}
		grammar.AddRule("CljStatement <- CljDef / CljDefn / CljDefmacro / CljExplain / CljRelation", StartCljStatement);
		grammar.PrependChoice("Statement", "CljStatement");
	}

	unique_ptr<Tokenizer> CreateTokenizer(CreateTokenizerInput &input) override {
		return make_uniq<CljTokenizer>(input.keyword_helper, macros);
	}

private:
	//! Lives as long as the database's config, so every connection sees the same macros.
	shared_ptr<CljMacros> macros = make_shared_ptr<CljMacros>();
};

static void LoadInternal(ExtensionLoader &loader) {
	RegisterCoreStages();
	auto &config = DBConfig::GetConfig(loader.GetDatabaseInstance());
	DialectExtension::Register(config, make_uniq<CljDialect>());
}

} // namespace duckdb

extern "C" {
DUCKDB_CPP_EXTENSION_ENTRY(clj_query, loader) {
	duckdb::LoadInternal(loader);
}
}
