// T-SQL to Postgres and back SQL converter POC.
// Author/project location: https://github.com/phoenicyan/sql_transpiler.
// Created: 09/14/2025 Phoenix, AZ
// Misc: the POC project was created with assitance from gemini.google.com.
//
//  Copyright (c) 2025 Konstantin Izmailov. All rights reserved.
//  Apache License
//

#include "pch.h"
#include <peglib.h>
#include <fstream>
#include <iostream>
#include <string>
#include <filesystem>
#include <fmt/ranges.h>

/*
   ============================================================================
                                  GRAMMARS
   ============================================================================
*/

static std::string pgsql_grammar = R"PEG(
Statements <- EOS* (Statement EOS)* Statement? EOI

Statement <- (Spacing? Expression )* Spacing?

Expression <- Parenthesized / StringLiteral / Number / LimitClause / IdentifierOrKeyword / Punctuation

Parenthesized <- '(' EOS* (Statement EOS)* Statement? ')'

~Spacing <- (Whitespace / Comment)+

Comment <- SingleLineComment / MultiLineComment

SingleLineComment <- SLCprefix (!EOL .)*
~SLCprefix <- '--'

MultiLineComment  <- MLCprefix (!MLCsuffix .)* MLCsuffix / MLC2 (!MLC2 .)* MLC2
~MLCprefix <- '/*'
~MLCsuffix <- '*/'
~MLC2 <- '$$'

Whitespace <- [ \t\n\r\[\]]+

Identifier      <- !Keyword < [a-zA-Z_] [a-zA-Z0-9_]* >
QtIdentifier      <- '"' [^"]* '"'
Keyword <- 'ALTER'i / 'CREATE'i / 'DELETE'i / 'DROP'i / 'INSERT'i / 'SELECT'i / 'SET'i / 'SHOW'i / 'TRUNCATE'i / 'UPDATE'i / 'START'i / 'COMMIT'i / 'ROLLBACK'i

IdentifierOrKeyword <- Keyword / QtIdentifier / Identifier

Number          <- <[+-]? [0-9]+ ('.' [0-9]+)?>

StringLiteral   <- "'" ( "''" / !"'" . )* "'"

Punctuation     <- [~!@#$%^&*=+:<>\\/,.?|-]

LimitClause     <- 'LIMIT'i Spacing Number { no_ast_opt }

EOL <- '\n' / '\r\n' / '\r' # End of Line
EOS <- ';'                  # End of Statement
~EOI <- !.                   # End of Input
)PEG";

static std::string tsql_grammar = R"PEG(
Statements <- EOS* (Statement EOS)* Statement? EOI

Statement <- (Spacing? Expression )* Spacing?

Expression <- Parenthesized / StringLiteral / Number / TopClause / IdentifierOrKeyword / Punctuation

Parenthesized <- '(' EOS* (Statement EOS)* Statement? ')'

~Spacing <- (Whitespace / Comment)+

Comment <- SingleLineComment / MultiLineComment

SingleLineComment <- SLCprefix (!EOL .)*
~SLCprefix <- '--'

MultiLineComment  <- MLCprefix (!MLCsuffix .)* MLCsuffix / MLC2 (!MLC2 .)* MLC2
~MLCprefix <- '/*'
~MLCsuffix <- '*/'
~MLC2 <- '$$'

Whitespace <- [ \t\n\r]+

Identifier      <- !Keyword < [a-zA-Z_] [a-zA-Z0-9_]* >
QtIdentifier    <- '[' [^\]]* ']' / '"' [^"]* '"'
Keyword <- 'ALTER'i / 'CREATE'i / 'DELETE'i / 'DROP'i / 'INSERT'i / 'SELECT'i / 'SET'i / 'SHOW'i / 'TRUNCATE'i / 'UPDATE'i / 'START'i / 'COMMIT'i / 'ROLLBACK'i

IdentifierOrKeyword <- Keyword / QtIdentifier / Identifier

Number          <- <[+-]? [0-9]+ ('.' [0-9]+)?>

StringLiteral   <- "'" ( "''" / !"'" . )* "'"

Punctuation     <- [~!@#$%^&*=+:<>\\/,.?|-]

TopClause       <- 'TOP'i Spacing Number { no_ast_opt }

EOL <- '\n' / '\r\n' / '\r' # End of Line
EOS <- ';' / 'GO'i           # End of Statement
~EOI <- !.                   # End of Input
)PEG";

/*
   ============================================================================
                                  AST & PARSERS
   ============================================================================
*/

class IParseTreeVisitor;

class CustomType {
public:
    void Accept(IParseTreeVisitor* pVisitor);
};

using CustomAst = peg::AstBase<CustomType>;

peg::parser& pgsql_parser() {
    static peg::parser parser(pgsql_grammar);
    parser.enable_ast<CustomAst>();
    return parser;
}

peg::parser& tsql_parser() {
    static peg::parser parser(tsql_grammar);
    parser.enable_ast<CustomAst>();
    return parser;
}

/*
   ============================================================================
                                  TRANSFORMERS
   ============================================================================
*/
enum OUTPUT_TYPE {
    INPLACE,    // replace token inplace
    APPEND,     // remove existing token(s) and append new one at the end
    INJECT_0,   // inject into position #0
};

struct OutputInstruction {
    OUTPUT_TYPE type;
    std::string text;
};

struct TransformPredicate {
    unsigned tag;       // e.g. peg::str2tag("QtIdentifier")
    bool (*transform)(const CustomAst& ast, OutputInstruction& instruction);    // returns true if transform applied
};

TransformPredicate pgsql_transformers[] = {
    { peg::str2tag("QtIdentifier"), [](const CustomAst& ast, OutputInstruction& instruction) { instruction = { INPLACE, std::string("[") + std::string(ast.token).substr(1, ast.token.size() - 2) + "]" }; return true; }},
    { peg::str2tag("LimitClause"), [](const CustomAst& ast, OutputInstruction& instruction) { instruction = { INJECT_0, std::string("TOP ") + std::string(ast.nodes[0]->token) + " " }; return true; }},
    { 0, nullptr }
};

TransformPredicate tsql_transformers[] = {
    { peg::str2tag("QtIdentifier"), [](const CustomAst& ast, OutputInstruction& instruction) { instruction = { INPLACE, std::string("\"") + std::string(ast.token).substr(1, ast.token.size() - 2) + "\"" }; return true; }},
    { peg::str2tag("TopClause"), [](const CustomAst& ast, OutputInstruction& instruction) { instruction = { APPEND, std::string(" LIMIT ") + std::string(ast.nodes[0]->token) }; return true; }},
    { 0, nullptr }
};

/*
   ============================================================================
                             INTERNAL REPRESENTATION
   ============================================================================
*/

enum STMT_TYPE {
    STT_UNKNOWN, STT_ALTER, STT_CREATE, STT_DELETE, STT_DROP, STT_INSERT, STT_SELECT, STT_SET, STT_SHOW, STT_TRUNCATE, STT_UPDATE, STT_START, STT_COMMIT, STT_ROLLBACK
};

struct StatementIRep {
    STMT_TYPE _stt;
    std::string _text, _alt_text;
    size_t _alt_pos;    // insertion position for alternative text

    StatementIRep(std::string_view token) : _stt(STT_UNKNOWN), _alt_pos(std::string::npos) {
        std::string norm_token; // token in uppercase
        for (char c : token)
            norm_token.append(1, std::toupper(c));

        switch (peg::str2tag(norm_token.c_str())) {
        case peg::str2tag("ALTER"): _stt = STT_ALTER; break;
        case peg::str2tag("CREATE"): _stt = STT_CREATE; break;
        case peg::str2tag("DELETE"): _stt = STT_DELETE; break;
        case peg::str2tag("DROP"): _stt = STT_DROP; break;
        case peg::str2tag("INSERT"): _stt = STT_INSERT; break;
        case peg::str2tag("SELECT"): _stt = STT_SELECT; break;
        case peg::str2tag("SET"): _stt = STT_SET; break;
        case peg::str2tag("SHOW"): _stt = STT_SHOW; break;
        case peg::str2tag("TRUNCATE"): _stt = STT_TRUNCATE; break;
        case peg::str2tag("UPDATE"): _stt = STT_UPDATE; break;
        case peg::str2tag("START"): _stt = STT_START; break;
        case peg::str2tag("COMMIT"): _stt = STT_COMMIT; break;
        case peg::str2tag("ROLLBACK"): _stt = STT_ROLLBACK; break;
        }
    }

    void ProcessInstruction(const OutputInstruction& instruction) {
        switch (instruction.type) {
        case INPLACE: _text.append(instruction.text); break;
        case APPEND: _alt_text.assign(instruction.text); _alt_pos = std::string::npos;  break;
        case INJECT_0: _alt_text.assign(instruction.text); _alt_pos = 7;  break;
        }
    }
};

/*
   ============================================================================
                              PARSE TREE VISITOR
   ============================================================================
*/
class IParseTreeVisitor
{
public:
    IParseTreeVisitor(const std::string& originalStmt, void* pContext)
        : _originalStmt(originalStmt)
        , _pContext(pContext) {
        getOffsetsLengths(_originalStmt, _lineOfsLens);
    }

    virtual void Visit(const CustomAst& ast) = 0;

protected:
    static void getOffsetsLengths(const std::string& text, std::vector<std::pair<size_t, size_t>>& line_data) {
        size_t current_pos = 0, start_of_line = 0;

        while ((current_pos = text.find('\n', start_of_line)) != std::string::npos) {
            line_data.push_back({ start_of_line, current_pos - start_of_line });
            start_of_line = current_pos + 1;
        }

        size_t last_line_length = text.length() - start_of_line;
        if (last_line_length > 0 || start_of_line < text.length()) {
            line_data.push_back({ start_of_line, last_line_length });
        }
    }

    void* _pContext;
    std::string _originalStmt;
    std::vector<std::pair<size_t, size_t>> _lineOfsLens;   // pairs of offsets and lengths
};

void CustomType::Accept(IParseTreeVisitor* pVisitor) {
    pVisitor->Visit(*reinterpret_cast<CustomAst*>(this));
}

class CContext {
public:
    TransformPredicate* _transformers;
    void* _reserved;

    CContext(TransformPredicate* transformers) : _transformers(transformers), _reserved(nullptr) {
    }
};

class CParseTreeVisitor : public IParseTreeVisitor {
    std::pair<size_t, size_t> _printedCount;    // pair of the index of the last printed line, and the total chars already printed
    std::vector<StatementIRep> _statements;

public:
    CParseTreeVisitor(const std::string& originalStmt, void* pContext) : IParseTreeVisitor(originalStmt.c_str(), pContext), _printedCount({ 0, 0 }) {
    }

    void Visit(const CustomAst& ast) override {
        if (ast.tag == peg::str2tag("Statement") && ast.nodes.size() > 0 && ast.nodes[0]->tag == peg::str2tag("Keyword")) {
            _statements.push_back(StatementIRep(ast.nodes[0]->token));
        }

        for (const auto& node : ast.nodes) {
            // print chars from the last printed position to the node
            for (size_t i = _printedCount.first; i < node->line - 1; ++i) {
                const size_t currentOffset = _lineOfsLens[i].first;
                const size_t currentLen = _lineOfsLens[i].second;
                if (_printedCount.second < currentOffset + currentLen) {
                    std::string& output = _statements.back()._text;
                    output.append(_originalStmt.substr(_printedCount.second, currentOffset + currentLen - _printedCount.second + 1));
                    _printedCount = { i, currentOffset + currentLen + 1 };
                }
            }

            auto transformers = ((CContext*)_pContext)->_transformers;

            // print either token or visit the node
            OutputInstruction instruction;
            if (node->is_token) {
                std::string& output = _statements.back()._text;
                const size_t currentOffset = _lineOfsLens[node->line - 1].first + node->column - 1;
                const size_t currentLen = _lineOfsLens[node->line - 1].second;
                if (_printedCount.second < currentOffset) {
                    output.append(_originalStmt.substr(_printedCount.second, currentOffset - _printedCount.second));
                    _printedCount.second = currentOffset;
                }

                if (node->tag == transformers[0].tag && transformers[0].transform(*node, instruction)) {
                    _statements.back().ProcessInstruction(instruction);
                }
                else {
                    output.append(node->token);   // instead of getLRTerm(*node)
                }

                _printedCount.second += node->token.size();
            }
            else if (node->tag == transformers[1].tag && transformers[1].transform(*node, instruction)) {
                _statements.back().ProcessInstruction(instruction);
                // updated the _printedCount to avoid duplicate printing of the processed clause
                auto num = node->nodes[0];
                const size_t currentOffset = _lineOfsLens[num->line - 1].first + num->column - 1;
                const size_t currentLen = _lineOfsLens[num->line - 1].second;
                _printedCount = { num->line - 1, currentOffset + num->token.size() };
            }
            else {
                node->Accept(this);
            }
        }
    }

    const std::vector<StatementIRep>& GetStatements() const {
        return _statements;
    }

    const std::string GetStatementsText() const {
        std::string text;
        for (auto& stmt : _statements) {
            std::string s(stmt._text);
            if (!stmt._alt_text.empty())
                s.insert(stmt._alt_pos != std::string::npos ? stmt._alt_pos : s.length() - 1, stmt._alt_text);
            text.append(s);
        }

        return text;
    }
};

/*
   ============================================================================
                                 TRANSPILE
   ============================================================================
*/

bool Transpile(peg::parser& parser, TransformPredicate* transformers, const char* szInput, const char* szExpected) {
    std::shared_ptr<CustomAst> ast;

    if (!parser.parse(szInput, ast))
        return false;

    ast = parser.optimize_ast(ast);

    //fmt::print("AST (optimized): {}\n{}\n", szInput, peg::ast_to_s(ast));

    if (ast) {
        CContext context(transformers);
        CParseTreeVisitor visitor(szInput, &context);
        visitor.Visit(*ast);

        std::cout << "Statements parsed: " << visitor.GetStatements().size() << std::endl << std::endl;

        std::string actual(visitor.GetStatementsText());
        std::string expected(szExpected);

        return std::equal(actual.begin(), actual.end(), expected.begin(), expected.end(),
            [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) == std::tolower(static_cast<unsigned char>(b));
            });
    }

    return false;
}

/*
   ============================================================================
                                 TEST SAMPLES
   ============================================================================
*/

TEST(TestCase1, TestName4) {
    EXPECT_TRUE(Transpile(pgsql_parser(), pgsql_transformers, "Select max(\"col1\") FROM \"tbl\" LIMIT 10;", "Select TOP 10 max([col1]) FROM [tbl];"));
}

TEST(TestCase1, TestName5) {
    EXPECT_TRUE(Transpile(tsql_parser(), tsql_transformers, "Select TOP 10 max([dbo].[col1]) FROM [dbo].[tbl];", "Select max(\"dbo\".\"col1\") FROM \"dbo\".\"tbl\" LIMIT 10;"));
}

/*
   ============================================================================
                                 APP ENTRY POINT
   ============================================================================
*/

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
