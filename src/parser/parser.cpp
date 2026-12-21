#include "parser/parser.h"
#include <fmt/format.h>
#include <algorithm>
#include <cctype>
#include <string>
#include <set>

namespace sqltiny::parser {

namespace {

/// SHOW ... LIKE / WHERE 表达式里取第一个字符串字面量作过滤条件。
/// DBeaver 建表后发 `SHOW FULL TABLES FROM db WHERE Tables_in_db = 'NewTable'`,
/// 把 'NewTable' 提到 AST, 同时消费掉 WHERE, 避免被 parse_all() 当成下一条语句。
bool first_string_literal(const ast::Expression& e, std::string& out) {
    if (e.kind == ast::ExprKind::Literal && e.literal.is_string()) {
        out = e.literal.v_str;
        return true;
    }
    if (e.lhs && first_string_literal(*e.lhs, out)) return true;
    if (e.rhs && first_string_literal(*e.rhs, out)) return true;
    if (e.operand && first_string_literal(*e.operand, out)) return true;
    for (auto& a : e.func_args) if (a && first_string_literal(*a, out)) return true;
    return false;
}

/// 无 AS 时允许作别名的非保留关键字白名单(MySQL 语义)。
/// 结构关键字(FROM/WHERE/GROUP/ORDER...)绝不能进白名单, 否则会被误当成别名破坏语句解析。
/// 典型场景: Database Client 的列元数据查询 `COLUMN_COMMENT comment, COLUMN_KEY \`key\``。
bool is_bare_alias_keyword(TokenKind k) {
    switch (k) {
        case TokenKind::KwComment: case TokenKind::KwKey:
        case TokenKind::KwInt: case TokenKind::KwInteger: case TokenKind::KwTinyInt:
        case TokenKind::KwSmallInt: case TokenKind::KwBigInt:
        case TokenKind::KwDecimal: case TokenKind::KwNumeric:
        case TokenKind::KwFloat: case TokenKind::KwDouble: case TokenKind::KwReal:
        case TokenKind::KwChar: case TokenKind::KwVarchar: case TokenKind::KwText:
        case TokenKind::KwBlob: case TokenKind::KwDate: case TokenKind::KwTime:
        case TokenKind::KwDateTime: case TokenKind::KwTimestamp:
        case TokenKind::KwBoolean: case TokenKind::KwJson:
        case TokenKind::KwUnsigned: case TokenKind::KwSigned: case TokenKind::KwZerofill:
        // 新增的非结构性关键词同样要能作裸别名。典型场景:DBeaver 的元数据查询
        // `SELECT \`ENGINE\` engine FROM information_schema.TABLES ...`;
        // 不登记的话 ENGINE 会被 parse_all() 当成下一条语句的开头而报 1064。
        // 注意:子句边界词(FROM/WHERE/GROUP/ORDER/LIMIT/UNION/JOIN/ON 等)绝不能加进来。
        case TokenKind::KwEngine: case TokenKind::KwCollate: case TokenKind::KwValue:
        case TokenKind::KwIgnore: case TokenKind::KwDuplicate:
        case TokenKind::KwNames: case TokenKind::KwLevel: case TokenKind::KwIsolation:
        case TokenKind::KwRead: case TokenKind::KwWrite: case TokenKind::KwAutocommit:
        case TokenKind::KwCommitted: case TokenKind::KwUncommitted:
        case TokenKind::KwRepeatable: case TokenKind::KwSerializable:
        case TokenKind::KwCascade: case TokenKind::KwRestrict: case TokenKind::KwAction:
        case TokenKind::KwLock: case TokenKind::KwUnlock:
            return true;
        default: return false;
    }
}

std::string upper_copy(std::string s) {
    for (char& c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return s;
}

/// 把 "READ-COMMITTED" / "READ COMMITTED" / "read_committed" 归一成大写无分隔符
std::string normalize_level(std::string s) {
    std::string out;
    for (char c : s) {
        if (c == '-' || c == '_' || c == ' ' || c == '\t') continue;
        out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
    }
    return out;
}

/// 字符串 → HSQLDB TX_* 隔离级别常量, 0 = 未识别
int isolation_from_text(const std::string& s) {
    auto n = normalize_level(s);
    if (n == "READUNCOMMITTED") return static_cast<int>(ast::IsolationLevel::ReadUncommitted);
    if (n == "READCOMMITTED")   return static_cast<int>(ast::IsolationLevel::ReadCommitted);
    if (n == "REPEATABLEREAD")  return static_cast<int>(ast::IsolationLevel::RepeatableRead);
    if (n == "SERIALIZABLE")    return static_cast<int>(ast::IsolationLevel::Serializable);
    return 0;
}

/// 从一串 token 文本里找隔离级别 (优先取 "=" 或 "LEVEL" 之后的部分)
int isolation_from_tokens(const std::vector<std::string>& toks) {
    auto scan = [&](size_t from) {
        std::string joined;
        for (size_t i = from; i < toks.size(); ++i) joined += toks[i];
        return isolation_from_text(joined);
    };
    for (size_t i = 0; i < toks.size(); ++i) {
        if (toks[i] == "=" || toks[i] == "LEVEL") {
            int lvl = scan(i + 1);
            if (lvl) return lvl;
        }
    }
    return scan(0);
}

bool token_any(const std::vector<std::string>& toks, std::string_view needle) {
    for (auto& t : toks) if (t.find(needle) != std::string::npos) return true;
    return false;
}

} // namespace

// ========== 工具 ==========

Parser::Parser(std::string_view sql) : lx_(sql) {}

Token Parser::peek() {
    if (!has_peeked_) { peeked_ = lx_.next(); has_peeked_ = true; }
    return peeked_;
}
Token Parser::consume() {
    if (has_peeked_) {
        has_peeked_ = false;
        return peeked_;
    }
    return lx_.next();
}
Token Parser::expect(TokenKind k, std::string_view what) {
    Token t = peek();
    if (t.kind != k) {
        throw ParseError(t.line, t.col, fmt::format("expected {}, got {} '{}'",
            what, static_cast<int>(t.kind), t.text));
    }
    return consume();
}
bool Parser::match(TokenKind k) { return peek().kind == k; }
bool Parser::match_consume(TokenKind k) {
    if (match(k)) { consume(); return true; }
    return false;
}
void Parser::skip_semicolon() {
    if (match_consume(TokenKind::Semi)) return;
    // 允许末尾没分号
    if (!match(TokenKind::Eof)) {
        // 有些场景下分号可省,暂时 tolerate
    }
}

void Parser::skip_ddl_options() {
    // MySQL/DBeaver 会在 CREATE DATABASE/SCHEMA/TABLE 后附加
    //   DEFAULT CHARACTER SET utf8 / DEFAULT COLLATE utf8_general_ci /
    //   ENGINE=InnoDB / AUTO_INCREMENT=1 / COMMENT='...' ...
    // SQLTiny 不实现这些选项,但必须消费掉,否则 parse_all() 会把它们
    // 当作下一条语句并抛 "unexpected start of statement: 'DEFAULT'"。
    // 停在分号/Eof,让多语句 SQL 仍能被正确切分。
    int depth = 0;
    while (true) {
        Token t = peek();
        if (t.kind == TokenKind::Eof || t.kind == TokenKind::Error ||
            (t.kind == TokenKind::Semi && depth == 0)) break;
        if (t.kind == TokenKind::LParen) ++depth;
        else if (t.kind == TokenKind::RParen && depth > 0) --depth;
        consume();
    }
}

std::string Parser::ident_text() {
    Token t = consume();
    if (t.kind == TokenKind::Ident || t.kind == TokenKind::QuotedIdent) return t.text;
    // 关键字也能当标识符(不是所有关键字,但宽松处理)
    if (static_cast<int>(t.kind) >= static_cast<int>(TokenKind::Kw_START) &&
        static_cast<int>(t.kind) <= static_cast<int>(TokenKind::Kw_END)) {
        return t.text;
    }
    throw ParseError(t.line, t.col, fmt::format("expected identifier, got '{}'", t.text));
}

std::string Parser::kw_or_ident() {
    Token t = peek();
    if (t.kind == TokenKind::Ident || t.kind == TokenKind::QuotedIdent) { consume(); return t.text; }
    // PG 客户端(lib/pq/DBX/GoNavi)用双引号引标识符,如 CREATE DATABASE "testtest";
    // lexer 把 "..." 归为 String token,在名字位置按标识符处理(别名分支已这样做)。
    if (t.kind == TokenKind::String) { consume(); return t.text; }
    if (static_cast<int>(t.kind) >= static_cast<int>(TokenKind::Kw_START) &&
        static_cast<int>(t.kind) <= static_cast<int>(TokenKind::Kw_END)) {
        consume();
        return t.text;
    }
    throw ParseError(t.line, t.col, fmt::format("expected name, got '{}'", t.text));
}

// ========== 入口 ==========

ast::StmtPtr Parser::parse_stmt() {
    ast::StmtPtr s = parse_top();
    skip_semicolon();
    return s;
}

std::vector<ast::StmtPtr> Parser::parse_all() {
    std::vector<ast::StmtPtr> out;
    while (!match(TokenKind::Eof)) {
        out.push_back(parse_top());
        // 分号可选
        match_consume(TokenKind::Semi);
    }
    return out;
}

ast::StmtPtr Parser::parse_top() {
    Token t = peek();
    switch (t.kind) {
        case TokenKind::KwSelect: case TokenKind::KwAll: case TokenKind::KwDistinct:
        case TokenKind::KwWith:
            return parse_select();
        case TokenKind::KwExplain: {
            consume();  // EXPLAIN
            auto s = parse_select();
            s->select_->explain = true;
            return s;
        }
        case TokenKind::KwInsert:    return parse_insert();
        case TokenKind::KwReplace:   return parse_insert();  // REPLACE INTO → InsertStmt.replace
        case TokenKind::KwUpdate:    return parse_update();
        case TokenKind::KwDelete:    return parse_delete();
        case TokenKind::KwTruncate:  return parse_truncate();
        case TokenKind::KwAlter:     return parse_alter_table();
        case TokenKind::KwRename:    return parse_rename_table();
        case TokenKind::KwCreate: {
            consume(); // CREATE
            auto nt = peek();
            if (nt.kind == TokenKind::KwDatabase || nt.kind == TokenKind::KwSchema)
                return parse_create_database();
            if (nt.kind == TokenKind::KwTable || nt.kind == TokenKind::KwTemporary)
                return parse_create_table();
            if (nt.kind == TokenKind::KwIndex || nt.kind == TokenKind::KwUnique)
                return parse_create_index();
            if (nt.kind == TokenKind::KwView)
                return parse_create_view();
            throw ParseError(nt.line, nt.col, fmt::format("expected TABLE/DATABASE/INDEX/VIEW after CREATE, got '{}'", nt.text));
        }
        case TokenKind::KwDrop: {
            consume(); // DROP
            auto nt = peek();
            if (nt.kind == TokenKind::KwDatabase || nt.kind == TokenKind::KwSchema)
                return parse_drop_database();
            if (nt.kind == TokenKind::KwTable)
                return parse_drop_table();
            throw ParseError(nt.line, nt.col, fmt::format("expected TABLE or DATABASE after DROP, got '{}'", nt.text));
        }
        case TokenKind::KwUse:       return parse_use();
        case TokenKind::KwShow:      return parse_show();
        case TokenKind::KwDescribe: case TokenKind::KwDesc: return parse_describe();
        case TokenKind::KwSet:       return parse_set();
        case TokenKind::KwCommit: {
            consume();
            match_consume(TokenKind::KwWork);          // COMMIT WORK
            auto r = std::make_unique<ast::Statement>();
            r->kind = ast::StmtKind::Commit;
            return r;
        }
        case TokenKind::KwRollback: {
            consume();
            auto r = std::make_unique<ast::Statement>();
            if (match_consume(TokenKind::KwTo)) {       // ROLLBACK TO [SAVEPOINT] name
                match_consume(TokenKind::KwSavepoint);
                r->kind = ast::StmtKind::RollbackToSavepoint;
                r->savepoint_name = kw_or_ident();
                return r;
            }
            match_consume(TokenKind::KwWork);          // ROLLBACK WORK
            r->kind = ast::StmtKind::Rollback;
            return r;
        }
        case TokenKind::KwBegin: {
            consume();
            match_consume(TokenKind::KwWork);          // BEGIN WORK
            auto r = std::make_unique<ast::Statement>();
            r->kind = ast::StmtKind::Begin;
            return r;
        }
        case TokenKind::KwStart: {                     // START TRANSACTION [ISOLATION LEVEL ...]
            consume();
            match_consume(TokenKind::KwTransaction);
            auto r = std::make_unique<ast::Statement>();
            r->kind = ast::StmtKind::StartTransaction;
            std::vector<std::string> toks;
            while (!match(TokenKind::Eof) && !match(TokenKind::Semi)) {
                toks.push_back(upper_copy(consume().text));
            }
            auto set = std::make_unique<ast::SetStmt>();
            set->kind = ast::SetStmt::Kind::IsolationLevel;
            set->session_default = false;              // 只对这一个事务生效
            set->isolation_level = isolation_from_tokens(toks);
            if (!set->isolation_level) set->kind = ast::SetStmt::Kind::Ignored;
            r->set_ = std::move(set);
            return r;
        }
        case TokenKind::KwSavepoint: {
            consume();
            auto r = std::make_unique<ast::Statement>();
            r->kind = ast::StmtKind::Savepoint;
            r->savepoint_name = kw_or_ident();
            return r;
        }
        case TokenKind::KwRelease: {
            consume();
            match_consume(TokenKind::KwSavepoint);
            auto r = std::make_unique<ast::Statement>();
            r->kind = ast::StmtKind::ReleaseSavepoint;
            r->savepoint_name = kw_or_ident();
            return r;
        }
        default:
            throw ParseError(t.line, t.col,
                fmt::format("unexpected start of statement: '{}'", t.text));
    }
}

// ========== 表达式层(递归下降) ==========

ast::ExprPtr Parser::parse_expr() { return parse_or_expr(); }

ast::ExprPtr Parser::parse_or_expr() {
    auto left = parse_and_expr();
    while (match_consume(TokenKind::KwOr)) {
        auto right = parse_and_expr();
        left = ast::Expression::make_binary(ast::BinOp::Or, std::move(left), std::move(right));
    }
    return left;
}
ast::ExprPtr Parser::parse_and_expr() {
    auto left = parse_not_expr();
    while (match_consume(TokenKind::KwAnd)) {
        auto right = parse_not_expr();
        left = ast::Expression::make_binary(ast::BinOp::And, std::move(left), std::move(right));
    }
    return left;
}
ast::ExprPtr Parser::parse_not_expr() {
    if (match_consume(TokenKind::KwNot)) {
        auto operand = parse_not_expr();
        auto e = std::make_unique<ast::Expression>();
        e->kind = ast::ExprKind::UnaryOp;
        e->unary = ast::Expression::UnaryKind::Not;
        e->operand = std::move(operand);
        return e;
    }
    return parse_comparison();
}

ast::BinOp Parser::token_to_binop(TokenKind k) {
    switch (k) {
        case TokenKind::Lt: return ast::BinOp::Lt;
        case TokenKind::Gt: return ast::BinOp::Gt;
        case TokenKind::Le: return ast::BinOp::Le;
        case TokenKind::Ge: return ast::BinOp::Ge;
        case TokenKind::Eq: return ast::BinOp::Eq;
        case TokenKind::Ne: return ast::BinOp::Ne;
        case TokenKind::NullSafeEq: return ast::BinOp::NullSafeEq;
        default: throw std::runtime_error("not a comparison");
    }
}

ast::ExprPtr Parser::parse_comparison() {
    auto left = parse_additive();
    Token t = peek();
    // 链式 A < B < C 这里不支持,只单对单
    if (t.kind == TokenKind::Lt || t.kind == TokenKind::Gt ||
        t.kind == TokenKind::Le || t.kind == TokenKind::Ge ||
        t.kind == TokenKind::Eq || t.kind == TokenKind::Ne ||
        t.kind == TokenKind::NullSafeEq) {
        consume();
        auto right = parse_additive();
        return ast::Expression::make_binary(token_to_binop(t.kind), std::move(left), std::move(right));
    }
    // BETWEEN lo AND hi → (left >= lo) AND (left <= hi)
    if (match_consume(TokenKind::KwBetween)) {
        auto lo = parse_additive();
        expect(TokenKind::KwAnd, "AND");
        auto hi = parse_additive();
        auto ge = ast::Expression::make_binary(ast::BinOp::Ge, left->clone(), std::move(lo));
        auto le = ast::Expression::make_binary(ast::BinOp::Le, std::move(left), std::move(hi));
        return ast::Expression::make_binary(ast::BinOp::And, std::move(ge), std::move(le));
    }
    // IS [NOT] NULL
    if (match_consume(TokenKind::KwIs)) {
        bool negate = match_consume(TokenKind::KwNot);
        expect(TokenKind::KwNull, "NULL");
        auto e = std::make_unique<ast::Expression>();
        e->kind = ast::ExprKind::UnaryOp;
        e->unary = negate ? ast::Expression::UnaryKind::IsNotNull
                          : ast::Expression::UnaryKind::IsNull;
        e->operand = std::move(left);
        return e;
    }
    // [NOT] IN / [NOT] LIKE —— NOT 必须和它后面的谓词一起消费。
    // 旧实现先在「NOT IN」分支吞掉 NOT,若后面跟的是 LIKE 则会继续落到普通 LIKE,
    // 使 `a NOT LIKE 'x'` 退化成 `a LIKE 'x'`(由 smoke_sql_syntax 发现)。
    if (match_consume(TokenKind::KwNot)) {
        // NOT IN (...)
        if (match_consume(TokenKind::KwIn)) {
            auto e = std::make_unique<ast::Expression>();
            auto in_expr = std::make_unique<ast::Expression>();
            in_expr->kind = ast::ExprKind::FunctionCall;
            in_expr->func_name = "__in";
            expect(TokenKind::LParen, "(");
            in_expr->func_args.push_back(std::move(left));
            // IN (SELECT ...) 还是 IN (e1, e2, ...)
            if (match(TokenKind::KwSelect)) {
                auto sub = parse_select();
                auto sq = ast::Expression::make_subquery(std::move(sub));
                in_expr->func_args.push_back(std::move(sq));
            } else {
                while (!match(TokenKind::RParen)) {
                    in_expr->func_args.push_back(parse_expr());
                    match_consume(TokenKind::Comma);
                }
            }
            consume(); // )
            e->kind = ast::ExprKind::UnaryOp;
            e->unary = ast::Expression::UnaryKind::Not;
            e->operand = std::move(in_expr);
            return e;
        }
        // NOT LIKE 'pattern' [ESCAPE 'c']
        if (match_consume(TokenKind::KwLike)) {
            auto e = std::make_unique<ast::Expression>();
            auto like = std::make_unique<ast::Expression>();
            like->kind = ast::ExprKind::FunctionCall;
            like->func_name = "__like";
            like->func_args.push_back(std::move(left));
            // pattern 必须停在 AND/OR 之前:用 parse_expr() 会贪婪吞掉
            // `LIKE 'x' AND <其它谓词>` 的 AND 后半段,导致组合条件失效。
            like->func_args.push_back(parse_additive());
            if (match_consume(TokenKind::KwEscape))
                like->func_args.push_back(parse_additive());
            e->kind = ast::ExprKind::UnaryOp;
            e->unary = ast::Expression::UnaryKind::Not;
            e->operand = std::move(like);
            return e;
        }
        // NOT BETWEEN lo AND hi
        if (match_consume(TokenKind::KwBetween)) {
            auto lo = parse_additive();
            expect(TokenKind::KwAnd, "AND");
            auto hi = parse_additive();
            auto ge = ast::Expression::make_binary(ast::BinOp::Ge, left->clone(), std::move(lo));
            auto le = ast::Expression::make_binary(ast::BinOp::Le, std::move(left), std::move(hi));
            auto e = std::make_unique<ast::Expression>();
            e->kind = ast::ExprKind::UnaryOp;
            e->unary = ast::Expression::UnaryKind::Not;
            e->operand = ast::Expression::make_binary(ast::BinOp::And, std::move(ge), std::move(le));
            return e;
        }
        throw ParseError(t.line, t.col, "expected IN, LIKE or BETWEEN after NOT");
    }
    if (match_consume(TokenKind::KwIn)) {
        auto e = std::make_unique<ast::Expression>();
        e->kind = ast::ExprKind::FunctionCall;
        e->func_name = "__in";
        expect(TokenKind::LParen, "(");
        e->func_args.push_back(std::move(left));
        if (match(TokenKind::KwSelect)) {
            auto sub = parse_select();
            auto sq = ast::Expression::make_subquery(std::move(sub));
            e->func_args.push_back(std::move(sq));
        } else {
            while (!match(TokenKind::RParen)) {
                e->func_args.push_back(parse_expr());
                match_consume(TokenKind::Comma);
            }
        }
        consume();
        return e;
    }
    // LIKE( NOT 形式已与 NOT IN 合并到上面的 NOT 前缀分支)
    if (match_consume(TokenKind::KwLike)) {
        auto e = std::make_unique<ast::Expression>();
        e->kind = ast::ExprKind::FunctionCall;
        e->func_name = "__like";
        e->func_args.push_back(std::move(left));
        // 同上:pattern 停在 AND/OR 之前,避免吞掉组合谓词
        e->func_args.push_back(parse_additive());
        if (match_consume(TokenKind::KwEscape))
            e->func_args.push_back(parse_additive());
        return e;
    }
    return left;
}

ast::ExprPtr Parser::parse_additive() {
    auto left = parse_multiplicative();
    while (true) {
        if (match_consume(TokenKind::Plus)) {
            auto right = parse_multiplicative();
            left = ast::Expression::make_binary(ast::BinOp::Plus, std::move(left), std::move(right));
        } else if (match_consume(TokenKind::Minus)) {
            auto right = parse_multiplicative();
            left = ast::Expression::make_binary(ast::BinOp::Minus, std::move(left), std::move(right));
        } else if (match_consume(TokenKind::DoublePipe)) {
            // PG 字符串连接 a || b(MySQL 中也作 CONCAT 语义)
            auto right = parse_multiplicative();
            left = ast::Expression::make_binary(ast::BinOp::Concat, std::move(left), std::move(right));
        } else {
            break;
        }
    }
    return left;
}

ast::ExprPtr Parser::parse_multiplicative() {
    auto left = parse_unary();
    while (true) {
        if (match_consume(TokenKind::Star)) {
            // 注意:SELECT * 是在 column 位置处理,这里是表达式位置 a * b
            auto right = parse_unary();
            left = ast::Expression::make_binary(ast::BinOp::Star, std::move(left), std::move(right));
        } else if (match_consume(TokenKind::Slash)) {
            auto right = parse_unary();
            left = ast::Expression::make_binary(ast::BinOp::Slash, std::move(left), std::move(right));
        } else if (match_consume(TokenKind::Percent)) {
            auto right = parse_unary();
            left = ast::Expression::make_binary(ast::BinOp::Percent, std::move(left), std::move(right));
        } else if (match_consume(TokenKind::KwDiv)) {
            // MySQL: a DIV b —— 整除(向零截断)
            auto right = parse_unary();
            auto e = std::make_unique<ast::Expression>();
            e->kind = ast::ExprKind::FunctionCall;
            e->func_name = "__intdiv";
            e->func_args.push_back(std::move(left));
            e->func_args.push_back(std::move(right));
            left = std::move(e);
        } else {
            break;
        }
    }
    return left;
}

ast::ExprPtr Parser::parse_unary() {
    if (match_consume(TokenKind::Minus)) {
        auto operand = parse_unary();
        auto e = std::make_unique<ast::Expression>();
        e->kind = ast::ExprKind::UnaryOp;
        e->unary = ast::Expression::UnaryKind::Negate;
        e->operand = std::move(operand);
        return e;
    }
    if (match_consume(TokenKind::Plus)) {
        // 一元加号忽略
        return parse_unary();
    }
    return parse_postfix();
}

// PostgreSQL 风格类型转换:expr::type,支持 double precision / character varying(n) /
// timestamp [with|without time zone] / numeric(10,2) / int[] 等写法,
// 统一折叠成已有的 __cast(expr, 'type') 函数调用。
ast::ExprPtr Parser::parse_postfix() {
    auto expr = parse_primary();
    while (true) {
        // PostgreSQL JSON 操作符: X ->> 'key' (文本) / X -> 'key' (JSON)
        // 折叠成 __json_text(X, key) / __json_val(X, key)
        if (match(TokenKind::ArrowText) || match(TokenKind::Arrow)) {
            bool as_text = peek().kind == TokenKind::ArrowText;
            consume();
            auto key = parse_primary();
            auto e = std::make_unique<ast::Expression>();
            e->kind = ast::ExprKind::FunctionCall;
            e->func_name = as_text ? "__json_text" : "__json_val";
            e->func_args.push_back(std::move(expr));
            e->func_args.push_back(std::move(key));
            expr = std::move(e);
            continue;
        }
        if (!match_consume(TokenKind::Colon)) break;
        Token second = peek();
        if (second.kind != TokenKind::Colon) {
            throw ParseError(second.line, second.col, "unexpected ':' in expression");
        }
        consume();  // 第二个 ':'
        Token t = peek();
        bool is_type_tok = (t.kind == TokenKind::Ident || t.kind == TokenKind::QuotedIdent ||
                            (static_cast<int>(t.kind) >= static_cast<int>(TokenKind::Kw_START) &&
                             static_cast<int>(t.kind) <= static_cast<int>(TokenKind::Kw_END)));
        if (!is_type_tok) {
            throw ParseError(t.line, t.col, "expected type name after '::'");
        }
        consume();
        std::string type = t.text;
        auto lower_of = [](const std::string& s) {
            std::string out = s;
            std::transform(out.begin(), out.end(), out.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return out;
        };
        auto peek_is = [&](const char* kw) {
            Token p = peek();
            if (p.kind != TokenKind::Ident &&
                !(static_cast<int>(p.kind) >= static_cast<int>(TokenKind::Kw_START) &&
                  static_cast<int>(p.kind) <= static_cast<int>(TokenKind::Kw_END)))
                return false;
            return lower_of(p.text) == kw;
        };
        std::string ltype = lower_of(type);
        if (ltype == "double" && peek_is("precision")) {
            consume();
            type += " precision";
        } else if ((ltype == "character" || ltype == "char") && peek_is("varying")) {
            consume();
            type += " varying";
        } else if ((ltype == "timestamp" || ltype == "time") &&
                   (peek_is("with") || peek_is("without"))) {
            Token w = consume();
            type += " " + w.text;
            if (peek_is("time")) {
                Token tm = consume();
                type += " " + tm.text;
            }
            if (peek_is("zone")) {
                Token z = consume();
                type += " " + z.text;
            }
        }
        // 精度/长度修饰: numeric(10,2) / varchar(32)
        if (match(TokenKind::LParen)) {
            consume();
            type += "(";
            bool first = true;
            while (true) {
                Token p = peek();
                if (p.kind == TokenKind::Eof) {
                    throw ParseError(p.line, p.col, "unterminated type modifier");
                }
                if (match_consume(TokenKind::RParen)) {
                    type += ")";
                    break;
                }
                Token tk = consume();
                if (!first && tk.kind != TokenKind::Comma) type += " ";
                if (tk.kind != TokenKind::Comma) first = false;
                type += tk.text;
            }
        }
        // 数组标记 int[]
        while (match_consume(TokenKind::LBracket)) {
            expect(TokenKind::RBracket, "]");
            type += "[]";
        }
        auto e = std::make_unique<ast::Expression>();
        e->kind = ast::ExprKind::FunctionCall;
        e->func_name = "__cast";
        e->func_args.push_back(std::move(expr));
        e->func_args.push_back(ast::Expression::make_literal(types::Value::make_string(type)));
        expr = std::move(e);
    }
    return expr;
}

ast::ExprPtr Parser::parse_primary() {
    Token t = peek();
    // 字面量
    if (t.kind == TokenKind::Number) {
        consume();
        types::Value v;
        if (t.int_value == 0 && t.num_value != 0.0) {
            v = types::Value::make_double(t.num_value);
        } else {
            v = types::Value::make_int(t.int_value);
        }
        return ast::Expression::make_literal(std::move(v));
    }
    if (t.kind == TokenKind::String) {
        consume();
        return ast::Expression::make_literal(types::Value::make_string(t.text));
    }
    if (match_consume(TokenKind::KwNull)) {
        return ast::Expression::make_literal(types::Value::make_null());
    }
    if (match_consume(TokenKind::KwTrue)) {
        return ast::Expression::make_literal(types::Value::make_bool(true));
    }
    if (match_consume(TokenKind::KwFalse)) {
        return ast::Expression::make_literal(types::Value::make_bool(false));
    }
    // 括号:标量子查询 (SELECT ...) 或普通分组表达式
    if (match_consume(TokenKind::LParen)) {
        if (match(TokenKind::KwSelect)) {
            auto sub = parse_select();
            expect(TokenKind::RParen, ")");
            return ast::Expression::make_subquery(std::move(sub));
        }
        auto e = parse_expr();
        expect(TokenKind::RParen, ")");
        return e;
    }
    // EXISTS (SELECT ...)
    if (match_consume(TokenKind::KwExists)) {
        expect(TokenKind::LParen, "(");
        auto sub = parse_select();
        expect(TokenKind::RParen, ")");
        auto e = ast::Expression::make_subquery(std::move(sub));
        e->subquery_exists = true;
        return e;
    }
    // * (单独的 Star)
    if (match_consume(TokenKind::Star)) {
        auto e = std::make_unique<ast::Expression>();
        e->kind = ast::ExprKind::Star;
        e->table_star = false;
        return e;
    }
    // 占位符
    if (match_consume(TokenKind::Placeholder)) {
        auto e = std::make_unique<ast::Expression>();
        e->kind = ast::ExprKind::Placeholder;
        return e;
    }

    // CASE [base] WHEN c THEN r ... [ELSE e] END
    if (match_consume(TokenKind::KwCase)) {
        auto e = std::make_unique<ast::Expression>();
        e->kind = ast::ExprKind::Case;
        if (!match(TokenKind::KwWhen)) {
            // 简单 CASE:CASE <base> WHEN <value> THEN ...
            e->case_base = parse_expr();
        }
        while (match_consume(TokenKind::KwWhen)) {
            auto cond = parse_expr();
            expect(TokenKind::KwThen, "THEN");
            auto result = parse_expr();
            e->case_whens.emplace_back(std::move(cond), std::move(result));
        }
        if (e->case_whens.empty())
            throw ParseError(t.line, t.col, "CASE requires at least one WHEN");
        if (match_consume(TokenKind::KwElse)) {
            e->case_else = parse_expr();
        }
        expect(TokenKind::KwEnd, "END");
        return e;
    }

    // CURRENT_DATE / CURRENT_TIMESTAMP / CURRENT_TIME 在 MySQL 里可以不带括号,
    // 词法上是保留字;直接折成函数调用,否则会被当成列名求值 NULL。
    if (t.kind == TokenKind::KwCurrentDate || t.kind == TokenKind::KwCurrentTimestamp ||
        t.kind == TokenKind::KwCurrentTime) {
        consume();
        auto e = std::make_unique<ast::Expression>();
        e->kind = ast::ExprKind::FunctionCall;
        e->func_name = t.text;
        if (match(TokenKind::LParen)) {   // 带空括号的写法也接受
            consume();
            expect(TokenKind::RParen, ")");
        }
        return e;
    }

    // 标识符 / 关键字(函数名 或 列名)
    // M6 P1 GAP #5: 关键字与列名冲突时按标识符处理(如 WHERE status = 'paid')。
    // 只拒绝会终结/结构化表达式的保留字,其余关键字(STATUS/SQL 类型名等)都可作为列名。
    bool is_ident = (t.kind == TokenKind::Ident || t.kind == TokenKind::QuotedIdent);
    bool is_kw = static_cast<int>(t.kind) >= static_cast<int>(TokenKind::Kw_START) &&
                 static_cast<int>(t.kind) <= static_cast<int>(TokenKind::Kw_END);
    if (is_kw) {
        // 结构性保留字 —— 存小写,查找时把 token 文本转小写比较
        static const std::set<std::string> reserved = {
            // 表达式结构 / 子句边界
            "select", "from", "where", "and", "or", "not", "is", "in", "like",
            "between", "as", "on", "join", "inner", "outer",
            "full", "cross", "natural", "group", "by", "having", "order",
            "asc", "desc", "limit", "offset", "union", "intersect", "except",
            "case", "when", "then", "else", "end",
            // 语句级保留字 (database/schema 不在内 —— 是 DATABASE()/SCHEMA() 函数)
            "insert", "into", "values", "set", "update", "delete", "create",
            "drop", "table", "tables", "databases", "schemas", "use", "show",
            "describe", "explain", "primary", "foreign", "references",
            "constraint", "unique", "index", "check",
            "exists", "begin", "commit", "rollback", "savepoint",
            "release", "start", "transaction", "work", "to", "alter",
            "add", "column", "temporary",
        };
        std::string low;
        low.resize(t.text.size());
        std::transform(t.text.begin(), t.text.end(), low.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        if (reserved.count(low)) is_kw = false;
    }

    if (is_ident || is_kw) {
        consume();
        std::string name = t.text;
        int line = t.line, col = t.col;

        // PostgreSQL niladic 函数:current_user / session_user / current_role /
        // current_catalog / current_schema 可不带括号;MySQL 侧极少作为列名使用。
        if (peek().kind != TokenKind::LParen) {
            std::string low_name;
            low_name.resize(name.size());
            std::transform(name.begin(), name.end(), low_name.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (low_name == "current_user" || low_name == "session_user" ||
                low_name == "current_role" || low_name == "current_catalog" ||
                low_name == "current_schema") {
                auto e = std::make_unique<ast::Expression>();
                e->kind = ast::ExprKind::FunctionCall;
                e->func_name = name;
                return e;
            }
        }

        // 表限定 t.col 或函数名(后面紧跟 () )
        if (match_consume(TokenKind::Dot)) {
            // 可能是 t.col 或 t.*
            Token next = peek();
            if (next.kind == TokenKind::Star) {
                consume();
                return ast::Expression::make_star(name);
            }
            if (next.kind == TokenKind::Ident || next.kind == TokenKind::QuotedIdent ||
                (static_cast<int>(next.kind) >= static_cast<int>(TokenKind::Kw_START) &&
                 static_cast<int>(next.kind) <= static_cast<int>(TokenKind::Kw_END))) {
                consume();
                return ast::Expression::make_column(name, next.text);
            }
            throw ParseError(next.line, next.col, fmt::format("expected column name after '{}.", name));
        }

        // 函数调用
        if (match(TokenKind::LParen)) {
            return parse_function_call(name, line, col);
        }

        // 普通列
        auto e = ast::Expression::make_column(name);
        return e;
    }

    throw ParseError(t.line, t.col, fmt::format("unexpected token in expression: '{}'", t.text));
}

ast::ExprPtr Parser::parse_function_call(std::string name, int line, int col) {
    expect(TokenKind::LParen, "(");
    std::string lname;
    lname.resize(name.size());
    std::transform(name.begin(), name.end(), lname.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    // CAST(expr AS type) / CONVERT(expr, type) —— AS / 类型名不是普通表达式,
    // 单独解析,并折叠成 __cast(expr, 'type')。
    if (lname == "cast" || lname == "convert") {
        auto e = std::make_unique<ast::Expression>();
        e->kind = ast::ExprKind::FunctionCall;
        e->func_name = "__cast";
        e->func_args.push_back(parse_expr());
        if (lname == "cast") expect(TokenKind::KwAs, "AS");
        else                expect(TokenKind::Comma, ",");
        std::string type;
        int depth = 0;
        while (!(depth == 0 && (match(TokenKind::RParen) || match(TokenKind::Eof)))) {
            Token tk = consume();
            if (tk.kind == TokenKind::LParen) ++depth;
            else if (tk.kind == TokenKind::RParen) --depth;
            type += tk.text;
        }
        if (match(TokenKind::RParen)) consume();
        e->func_args.push_back(
            ast::Expression::make_literal(types::Value::make_string(type)));
        return e;
    }
    auto e = std::make_unique<ast::Expression>();
    e->kind = ast::ExprKind::FunctionCall;
    e->func_name = name;
    // COUNT(*) 特判
    if (match_consume(TokenKind::Star)) {
        e->func_star_arg = true;
        expect(TokenKind::RParen, ")");
        return e;
    }
    // COUNT(DISTINCT x) / SUM(DISTINCT x) / AVG(DISTINCT x)
    if (match_consume(TokenKind::KwDistinct)) e->func_distinct = true;
    // DATE_ADD(d, INTERVAL 1 DAY):把 INTERVAL n UNIT 折成 __interval(n, 'UNIT')
    auto parse_arg = [&]() -> ast::ExprPtr {
        if (match_consume(TokenKind::KwInterval)) {
            auto n = parse_expr();
            Token u = peek();
            if (u.kind != TokenKind::Ident &&
                !(static_cast<int>(u.kind) >= static_cast<int>(TokenKind::Kw_START) &&
                  static_cast<int>(u.kind) <= static_cast<int>(TokenKind::Kw_END)))
                throw ParseError(u.line, u.col, "expected interval unit");
            consume();
            std::vector<ast::ExprPtr> ia;
            ia.push_back(std::move(n));
            ia.push_back(ast::Expression::make_literal(types::Value::make_string(u.text)));
            return ast::Expression::make_function("__interval", std::move(ia));
        }
        return parse_expr();
    };
    if (match(TokenKind::RParen)) {
        // NOW(), CURRENT_TIMESTAMP, ROW_NUMBER() —— 不能直接 return,后面还要看 OVER (...)
        consume();
    } else {
        e->func_args.push_back(parse_arg());
        while (match_consume(TokenKind::Comma)) {
            e->func_args.push_back(parse_arg());
        }
        expect(TokenKind::RParen, ")");
    }
    // 窗口函数:ROW_NUMBER() OVER (PARTITION BY a ORDER BY b DESC)
    if (match_consume(TokenKind::KwOver)) {
        expect(TokenKind::LParen, "(");
        if (match_consume(TokenKind::KwPartition)) {
            expect(TokenKind::KwBy, "BY");
            e->win_partition.push_back(parse_expr());
            while (match_consume(TokenKind::Comma)) {
                e->win_partition.push_back(parse_expr());
            }
        }
        if (match_consume(TokenKind::KwOrder)) {
            expect(TokenKind::KwBy, "BY");
            do {
                auto oe = parse_expr();
                bool asc = true;
                if (match_consume(TokenKind::KwDesc)) asc = false;
                else match_consume(TokenKind::KwAsc);
                e->win_order.emplace_back(std::move(oe), asc);
            } while (match_consume(TokenKind::Comma));
        }
        expect(TokenKind::RParen, ")");
        e->is_window = true;
    }
    return e;
}

// ========== SELECT ==========

ast::StmtPtr Parser::parse_select() {
    auto stmt = std::make_unique<ast::SelectStmt>();
    // WITH [RECURSIVE] name [(cols)] AS (SELECT ...), ... SELECT ...
    if (match_consume(TokenKind::KwWith)) {
        bool recursive = match_consume(TokenKind::KwRecursive);
        do {
            ast::SelectStmt::CteDef cte;
            cte.name = kw_or_ident();
            cte.recursive = recursive;
            if (match_consume(TokenKind::LParen)) {
                do {
                    cte.column_names.push_back(kw_or_ident());
                } while (match_consume(TokenKind::Comma));
                expect(TokenKind::RParen, ")");
            }
            expect(TokenKind::KwAs, "AS");
            expect(TokenKind::LParen, "(");
            cte.query = parse_select();
            expect(TokenKind::RParen, ")");
            stmt->ctes.push_back(std::move(cte));
        } while (match_consume(TokenKind::Comma));
    }
    // [SELECT] [DISTINCT | ALL]
    Token t = consume();
    (void)t;
    if (match_consume(TokenKind::KwDistinct)) stmt->distinct = true;
    if (match_consume(TokenKind::KwAll)) { /* default, no-op */ }

    // 列列表
    while (!match(TokenKind::Semi) && !match(TokenKind::Eof) &&
           !match(TokenKind::KwFrom)) {
        auto expr = parse_expr();
        std::string alias;
        if (match_consume(TokenKind::KwAs)) {
            // MySQL 默认语义: AS "alias" / AS 'alias' 双引号或单引号串均可作列别名
            alias = match(TokenKind::String) ? consume().text : kw_or_ident();
        } else if (match(TokenKind::Ident) || match(TokenKind::QuotedIdent) ||
                   is_bare_alias_keyword(peek().kind)) {
            // 无 AS 也允许(含 COMMENT/类型类等非保留关键字)
            alias = kw_or_ident();
        } else if (match(TokenKind::String)) {
            // SELECT expr "alias" —— Database Client / DBeaver 元数据查询大量使用
            alias = consume().text;
        }
        stmt->columns.push_back({ std::move(expr), std::move(alias) });
        if (!match_consume(TokenKind::Comma)) break;
    }
    // SELECT FROM t —— 缺投影列表是语法错误(MySQL 1064)
    if (stmt->columns.empty()) {
        auto tk = peek();
        throw ParseError(tk.line, tk.col, "expected select expression list");
    }

    if (match_consume(TokenKind::KwFrom)) {
        if (match_consume(TokenKind::KwDual)) {
            // FROM DUAL —— MySQL/Oracle 兼容,等价于无表 SELECT
        } else {
            parse_from(*stmt);
            parse_joins(*stmt);
        }
    }

    if (match_consume(TokenKind::KwWhere)) {
        stmt->where = parse_expr();
    }
    if (match_consume(TokenKind::KwGroup)) {
        expect(TokenKind::KwBy, "BY");
        do {
            auto g = parse_expr();
            bool asc = true;
            if (match_consume(TokenKind::KwDesc)) asc = false;
            else match_consume(TokenKind::KwAsc);
            stmt->group_by.push_back({ std::move(g), asc });
        } while (match_consume(TokenKind::Comma));
    }
    if (match_consume(TokenKind::KwHaving)) {
        stmt->having = parse_expr();
    }
    if (match_consume(TokenKind::KwOrder)) {
        expect(TokenKind::KwBy, "BY");
        do {
            auto o = parse_expr();
            bool asc = true;
            if (match_consume(TokenKind::KwDesc)) asc = false;
            else match_consume(TokenKind::KwAsc);
            stmt->order_by.push_back({ std::move(o), asc });
        } while (match_consume(TokenKind::Comma));
    }
    if (match_consume(TokenKind::KwLimit)) {
        auto t2 = consume();
        if (t2.kind == TokenKind::Number) stmt->limit = t2.int_value;
        else throw ParseError(t2.line, t2.col, "expected number after LIMIT");
        if (match_consume(TokenKind::Comma)) {
            auto t3 = consume();
            if (t3.kind == TokenKind::Number) {
                stmt->offset = *stmt->limit;
                stmt->limit = t3.int_value;
            }
        } else if (match_consume(TokenKind::KwOffset)) {
            auto t3 = consume();
            if (t3.kind == TokenKind::Number) stmt->offset = t3.int_value;
        }
    }
    // UNION [ALL | DISTINCT] SELECT ... :AST 早有 set_op/set_right 字段,
    // 这里补上解析(右分支递归,因此 A UNION ALL B UNION ALL C 也能解析)。
    if (match_consume(TokenKind::KwUnion)) {
        bool all = match_consume(TokenKind::KwAll);
        if (!all) match_consume(TokenKind::KwDistinct);   // UNION DISTINCT 等价于 UNION
        stmt->set_op = all ? ast::SelectSetOp::UnionAll : ast::SelectSetOp::Union;
        stmt->set_right = parse_select();
    }

    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::Select;
    r->select_ = std::move(stmt);
    return r;
}

void Parser::parse_from(ast::SelectStmt& s) {
    do {
        if (match(TokenKind::LParen)) {
            // FROM (SELECT ...) [AS] alias —— 派生表
            consume();
            if (!match(TokenKind::KwSelect)) {
                auto t = peek();
                throw ParseError(t.line, t.col, "expected SELECT after '(' in FROM");
            }
            auto sub = parse_select();
            expect(TokenKind::RParen, ")");
            std::string alias;
            if (match_consume(TokenKind::KwAs))
                alias = match(TokenKind::String) ? consume().text : kw_or_ident();
            else if (match(TokenKind::Ident) || match(TokenKind::QuotedIdent) ||
                     is_bare_alias_keyword(peek().kind))
                alias = kw_or_ident();
            if (alias.empty()) alias = "__derived" + std::to_string(s.from_tables.size());
            s.from_tables.push_back(alias);
            s.from_aliases.push_back({ alias, alias });
            s.from_derived.push_back(std::move(sub));
        } else {
            auto t_alias = parse_table_ref_alias();
            s.from_tables.push_back(t_alias.first);
            s.from_aliases.push_back(t_alias);
            s.from_derived.push_back(nullptr);
        }
    } while (match_consume(TokenKind::Comma));

    // FROM a, b, c → MySQL 等价于 a CROSS JOIN b CROSS JOIN c。
    // 执行器只把 from_tables[0] 当主表,因此把其余表搬到 joins(隐式 CROSS JOIN)。
    if (s.from_tables.size() > 1) {
        for (size_t i = 1; i < s.from_tables.size(); ++i) {
            ast::JoinClause jc;
            jc.kind = ast::JoinKind::Cross;
            jc.table_name = s.from_tables[i];
            jc.alias = s.from_aliases[i].second;
            if (i < s.from_derived.size() && s.from_derived[i])
                jc.derived = std::move(s.from_derived[i]);
            s.joins.push_back(std::move(jc));
        }
        s.from_tables.resize(1);
        s.from_aliases.resize(1);
        s.from_derived.resize(1);
    }
}

std::pair<std::string, std::string> Parser::parse_table_ref_alias() {
    std::string table = parse_table_ref();
    std::string alias;
    if (match_consume(TokenKind::KwAs)) alias = match(TokenKind::String) ? consume().text : kw_or_ident();
    else if (match(TokenKind::Ident) || match(TokenKind::QuotedIdent) ||
             is_bare_alias_keyword(peek().kind)) alias = kw_or_ident();
    else if (match(TokenKind::String)) alias = consume().text;   // FROM t "alias"
    return { table, alias };
}

std::string Parser::parse_table_ref() {
    // t1 或 schema.t1
    std::string first = kw_or_ident();
    if (match_consume(TokenKind::Dot)) {
        std::string second = kw_or_ident();
        return first + "." + second;
    }
    return first;
}

void Parser::parse_joins(ast::SelectStmt& s) {
    while (true) {
        ast::JoinClause jc;
        // 处理 JOIN kind —— 双关键字组合
        Token pk = peek();
        if (match_consume(TokenKind::KwCross) && match_consume(TokenKind::KwJoin)) {
            jc.kind = ast::JoinKind::Cross;
        } else if (match_consume(TokenKind::KwNatural)) {
            // NATURAL [LEFT|RIGHT|CROSS] JOIN
            match_consume(TokenKind::KwLeft) || match_consume(TokenKind::KwRight) || match_consume(TokenKind::KwCross);
            match_consume(TokenKind::KwOuter);
            match_consume(TokenKind::KwJoin);
            jc.kind = ast::JoinKind::Inner;
        } else if (match_consume(TokenKind::KwInner) || match_consume(TokenKind::KwJoin)) {
            // INNER JOIN 或单字 JOIN
            match_consume(TokenKind::KwJoin);  // 双字 INNER JOIN 时再 consume JOIN; 单字 JOIN 已被上面 consume
            jc.kind = ast::JoinKind::Inner;
        } else if (match_consume(TokenKind::KwLeft)) {
            // LEFT [OUTER] JOIN
            match_consume(TokenKind::KwOuter);
            match_consume(TokenKind::KwJoin);
            jc.kind = ast::JoinKind::Left;
        } else if (match_consume(TokenKind::KwRight)) {
            // RIGHT [OUTER] JOIN
            match_consume(TokenKind::KwOuter);
            match_consume(TokenKind::KwJoin);
            jc.kind = ast::JoinKind::Right;
        } else {
            break;
        }
        if (match(TokenKind::LParen)) {
            // JOIN (SELECT ...) alias —— 派生表
            consume();
            if (!match(TokenKind::KwSelect)) {
                auto t = peek();
                throw ParseError(t.line, t.col, "expected SELECT after '(' in JOIN");
            }
            auto sub = parse_select();
            expect(TokenKind::RParen, ")");
            std::string alias;
            if (match_consume(TokenKind::KwAs))
                alias = match(TokenKind::String) ? consume().text : kw_or_ident();
            else if (match(TokenKind::Ident) || match(TokenKind::QuotedIdent) ||
                     is_bare_alias_keyword(peek().kind))
                alias = kw_or_ident();
            if (alias.empty()) alias = "__join_derived" + std::to_string(s.joins.size());
            jc.table_name = alias;
            jc.alias = alias;
            jc.derived = std::move(sub);
        } else {
            auto ref = parse_table_ref_alias();
            jc.table_name = ref.first;
            jc.alias = ref.second;
        }
        if (match_consume(TokenKind::KwOn)) jc.on = parse_expr();
        s.joins.push_back(std::move(jc));
    }
}

// ========== INSERT ==========

ast::StmtPtr Parser::parse_insert() {
    TokenKind first = consume().kind;         // INSERT 或 REPLACE
    auto stmt = std::make_unique<ast::InsertStmt>();
    if (first == TokenKind::KwReplace) stmt->replace = true;
    else {
        // SQLite 风格 INSERT OR REPLACE (兼容旧行为)
        if (match_consume(TokenKind::KwOr) && match_consume(TokenKind::KwReplace))
            stmt->replace = true;
    }
    // INSERT IGNORE
    if (match_consume(TokenKind::KwIgnore)) stmt->ignore = true;
    expect(TokenKind::KwInto, "INTO");

    stmt->table_name = parse_table_ref();

    // 可选列列表
    if (match_consume(TokenKind::LParen)) {
        if (match(TokenKind::RParen)) {
            consume();
        } else {
            do {
                stmt->columns.push_back(kw_or_ident());
            } while (match_consume(TokenKind::Comma));
            expect(TokenKind::RParen, ")");
        }
    }

    // VALUES / VALUE 或 SELECT 或 SET (P1-b)
    if (match_consume(TokenKind::KwValues) || match_consume(TokenKind::KwValue)) {
        do {
            expect(TokenKind::LParen, "(");
            std::vector<ast::ExprPtr> row;
            if (!match(TokenKind::RParen)) {
                do {
                    row.push_back(parse_expr());
                } while (match_consume(TokenKind::Comma));
            }
            consume(); // )
            stmt->value_rows.push_back(std::move(row));
        } while (match_consume(TokenKind::Comma));
    } else if (match_consume(TokenKind::KwSet)) {
        // INSERT ... SET col = expr, ... → 等价单行列插入
        stmt->value_rows.push_back({});
        do {
            std::string col = kw_or_ident();
            expect(TokenKind::Eq, "=");
            stmt->columns.push_back(std::move(col));
            stmt->value_rows[0].push_back(parse_expr());
        } while (match_consume(TokenKind::Comma));
    } else if (match(TokenKind::KwSelect)) {
        // INSERT … SELECT … :不要 match_consume,让 parse_select 自己处理 SELECT token
        auto sub = parse_select();
        stmt->select_source = std::move(sub);
    } else {
        auto t = peek();
        throw ParseError(t.line, t.col, "expected VALUES/VALUE/SET/SELECT after INSERT");
    }

    // ON DUPLICATE KEY UPDATE col = expr, ...
    if (match_consume(TokenKind::KwOn)) {
        expect(TokenKind::KwDuplicate, "DUPLICATE");
        expect(TokenKind::KwKey, "KEY");
        expect(TokenKind::KwUpdate, "UPDATE");
        do {
            std::string col = kw_or_ident();
            expect(TokenKind::Eq, "=");
            stmt->on_dup_update.emplace_back(std::move(col), parse_expr());
        } while (match_consume(TokenKind::Comma));
    }

    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::Insert;
    r->insert_ = std::move(stmt);
    return r;
}

// ========== UPDATE ==========

ast::StmtPtr Parser::parse_update() {
    consume(); // UPDATE
    auto stmt = std::make_unique<ast::UpdateStmt>();

    // 目标表 [AS] alias
    auto ref = parse_table_ref_alias();
    stmt->table_name = ref.first;
    stmt->alias = ref.second;

    // 多表 UPDATE: [INNER|LEFT] JOIN t2 [AS] a2 ON ...
    while (true) {
        if (!match(TokenKind::KwJoin) && !match(TokenKind::KwInner) &&
            !match(TokenKind::KwLeft) && !match(TokenKind::KwRight) &&
            !match(TokenKind::KwCross)) break;
        ast::JoinClause jc;
        if (match_consume(TokenKind::KwLeft)) {
            match_consume(TokenKind::KwOuter); match_consume(TokenKind::KwJoin);
            jc.kind = ast::JoinKind::Left;
        } else if (match_consume(TokenKind::KwRight)) {
            match_consume(TokenKind::KwOuter); match_consume(TokenKind::KwJoin);
            jc.kind = ast::JoinKind::Right;
        } else if (match_consume(TokenKind::KwCross)) {
            match_consume(TokenKind::KwJoin);
            jc.kind = ast::JoinKind::Cross;
        } else {
            match_consume(TokenKind::KwInner);  // 可选
            match_consume(TokenKind::KwJoin);
            jc.kind = ast::JoinKind::Inner;
        }
        auto jref = parse_table_ref_alias();
        jc.table_name = jref.first;
        jc.alias = jref.second;
        if (match_consume(TokenKind::KwOn)) jc.on = parse_expr();
        stmt->joins.push_back(std::move(jc));
    }

    expect(TokenKind::KwSet, "SET");
    do {
        std::string col = kw_or_ident();
        if (match_consume(TokenKind::Dot)) col += "." + kw_or_ident();   // 限定列名 a.n
        expect(TokenKind::Eq, "=");
        auto expr = parse_expr();
        stmt->set_clause.push_back({ std::move(col), std::move(expr) });
    } while (match_consume(TokenKind::Comma));
    if (match_consume(TokenKind::KwWhere)) {
        stmt->where = parse_expr();
    }
    if (match_consume(TokenKind::KwOrder)) {
        expect(TokenKind::KwBy, "BY");
        do {
            bool asc = true;
            auto e = parse_expr();
            if (match_consume(TokenKind::KwDesc)) asc = false;
            else match_consume(TokenKind::KwAsc);
            stmt->order_by.emplace_back(std::move(e), asc);
        } while (match_consume(TokenKind::Comma));
    }
    if (match_consume(TokenKind::KwLimit)) {
        Token n = consume();
        stmt->limit = n.int_value;
    }
    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::Update;
    r->update_ = std::move(stmt);
    return r;
}

// ========== DELETE ==========

ast::StmtPtr Parser::parse_delete() {
    consume(); // DELETE
    expect(TokenKind::KwFrom, "FROM");
    auto stmt = std::make_unique<ast::DeleteStmt>();
    auto ref = parse_table_ref_alias();
    stmt->table_name = ref.first;
    stmt->alias = ref.second;
    if (match_consume(TokenKind::KwWhere)) {
        stmt->where = parse_expr();
    }
    if (match_consume(TokenKind::KwOrder)) {
        expect(TokenKind::KwBy, "BY");
        do {
            bool asc = true;
            auto e = parse_expr();
            if (match_consume(TokenKind::KwDesc)) asc = false;
            else match_consume(TokenKind::KwAsc);
            stmt->order_by.emplace_back(std::move(e), asc);
        } while (match_consume(TokenKind::Comma));
    }
    if (match_consume(TokenKind::KwLimit)) {
        Token n = consume();
        stmt->limit = n.int_value;
    }
    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::Delete;
    r->delete_ = std::move(stmt);
    return r;
}

// ========== CREATE TABLE ==========

types::TypeInfo Parser::parse_column_type() {
    types::TypeInfo ti;
    Token t = consume();
    switch (t.kind) {
        case TokenKind::KwInt:
        case TokenKind::KwInteger: ti.type = types::SqlType::Int; break;
        case TokenKind::KwTinyInt: ti.type = types::SqlType::TinyInt; break;
        case TokenKind::KwSmallInt: ti.type = types::SqlType::SmallInt; break;
        case TokenKind::KwBigInt: ti.type = types::SqlType::BigInt; break;
        case TokenKind::KwDecimal:
        case TokenKind::KwNumeric: ti.type = types::SqlType::Decimal; break;
        case TokenKind::KwFloat:   ti.type = types::SqlType::Float; break;
        case TokenKind::KwDouble:  ti.type = types::SqlType::Double; break;
        case TokenKind::KwReal:    ti.type = types::SqlType::Double; break;
        case TokenKind::KwVarchar: ti.type = types::SqlType::Varchar; break;
        case TokenKind::KwChar:    ti.type = types::SqlType::Char; break;
        case TokenKind::KwText:    ti.type = types::SqlType::Text; break;
        case TokenKind::KwBlob:    ti.type = types::SqlType::Blob; break;
        case TokenKind::KwDate:    ti.type = types::SqlType::Date; break;
        case TokenKind::KwTime:    ti.type = types::SqlType::Time; break;
        case TokenKind::KwDateTime:ti.type = types::SqlType::DateTime; break;
        case TokenKind::KwTimestamp:ti.type = types::SqlType::Timestamp; break;
        case TokenKind::KwBoolean: ti.type = types::SqlType::Boolean; break;
        case TokenKind::KwJson:    ti.type = types::SqlType::Json; break;
        default: {
            // PostgreSQL 常见类型别名(bool/bytea/int2/int4/int8/float8/jsonb ...)
            std::string low;
            if (t.kind == TokenKind::Ident || t.kind == TokenKind::QuotedIdent) {
                low.resize(t.text.size());
                std::transform(t.text.begin(), t.text.end(), low.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            }
            if (low == "bool" || low == "boolean") ti.type = types::SqlType::Boolean;
            else if (low == "bytea") ti.type = types::SqlType::Blob;
            else if (low == "int2" || low == "smallint") ti.type = types::SqlType::SmallInt;
            else if (low == "int4" || low == "int" || low == "integer") ti.type = types::SqlType::Int;
            else if (low == "int8" || low == "bigint") ti.type = types::SqlType::BigInt;
            else if (low == "float4" || low == "real") ti.type = types::SqlType::Float;
            else if (low == "float8") ti.type = types::SqlType::Double;
            else if (low == "varchar" || low == "character varying") ti.type = types::SqlType::Varchar;
            else if (low == "char" || low == "character") ti.type = types::SqlType::Char;
            else if (low == "text") ti.type = types::SqlType::Text;
            else if (low == "numeric" || low == "decimal") ti.type = types::SqlType::Decimal;
            else if (low == "float") ti.type = types::SqlType::Float;
            else if (low == "date") ti.type = types::SqlType::Date;
            else if (low == "time") ti.type = types::SqlType::Time;
            else if (low == "timestamp" || low == "timestamptz") ti.type = types::SqlType::Timestamp;
            else if (low == "jsonb") ti.type = types::SqlType::Json;
            else throw ParseError(t.line, t.col, fmt::format("unknown type '{}'", t.text));
            break;
        }
    }
    // PostgreSQL 多词类型:DOUBLE PRECISION / CHARACTER VARYING / TIMESTAMP [WITH|WITHOUT TIME ZONE]
    {
        auto peek_word = [&]() -> std::string {
            Token p = peek();
            bool ok = (p.kind == TokenKind::Ident || p.kind == TokenKind::QuotedIdent ||
                       (static_cast<int>(p.kind) >= static_cast<int>(TokenKind::Kw_START) &&
                        static_cast<int>(p.kind) <= static_cast<int>(TokenKind::Kw_END)));
            if (!ok) return "";
            std::string w = p.text;
            std::transform(w.begin(), w.end(), w.begin(),
                           [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return w;
        };
        if (t.kind == TokenKind::KwDouble && peek_word() == "precision") {
            consume();
        } else if (t.kind == TokenKind::KwChar && peek_word() == "varying") {
            consume();
            ti.type = types::SqlType::Varchar;
        } else if (t.kind == TokenKind::KwTimestamp &&
                   (peek_word() == "with" || peek_word() == "without")) {
            consume();
            if (peek_word() == "time") consume();
            if (peek_word() == "zone") consume();
        }
    }
    // (precision, scale) 或 (length)
    if (match_consume(TokenKind::LParen)) {
        auto t2 = consume();
        if (t2.kind == TokenKind::Number) ti.length = static_cast<uint16_t>(t2.int_value);
        if (match_consume(TokenKind::Comma)) {
            auto t3 = consume();
            if (t3.kind == TokenKind::Number) ti.scale = static_cast<uint16_t>(t3.int_value);
        }
        expect(TokenKind::RParen, ")");
    }
    while (true) {
        if (match_consume(TokenKind::KwUnsigned)) ti.unsigned_ = true;
        else if (match_consume(TokenKind::KwSigned)) ti.unsigned_ = false;
        else break;
    }
    return ti;
}

ast::ColumnDef Parser::parse_column_def() {
    ast::ColumnDef def;
    def.name = kw_or_ident();
    def.type = parse_column_type();
    while (true) {
        if (match_consume(TokenKind::KwNot) && match_consume(TokenKind::KwNull)) { def.nullable = false; }
        else if (match_consume(TokenKind::KwNull)) { def.nullable = true; }
        else if (match_consume(TokenKind::KwPrimary) && match_consume(TokenKind::KwKey)) {
            def.is_primary_key = true; def.nullable = false;
        }
        else if (match_consume(TokenKind::KwAutoIncrement)) { def.is_auto_increment = true; }
        else if (match_consume(TokenKind::KwUnique)) {
            // 列级 UNIQUE [KEY] —— 引擎暂不以二级索引强制,解析并忽略
            match_consume(TokenKind::KwKey);
        }
        else if (match_consume(TokenKind::KwCheck)) {
            // 列级 CHECK (expr) —— 解析并忽略
            if (match_consume(TokenKind::LParen)) {
                int depth = 1;
                while (depth > 0 && !match(TokenKind::Eof)) {
                    TokenKind k = consume().kind;
                    if (k == TokenKind::LParen) ++depth;
                    else if (k == TokenKind::RParen) --depth;
                }
            }
        }
        else if (match_consume(TokenKind::KwDefault)) {
            auto e = parse_expr();
            def.default_value = std::shared_ptr<ast::Expression>(e.release());
        }
        else if (match_consume(TokenKind::KwComment)) {
            Token t = consume();
            if (t.kind == TokenKind::String) def.comment = t.text;
        }
        // MySQL 列级只要出现这些选项就能被 mysqldump 带出来,引擎不实现但必须消费掉
        else if (match_consume(TokenKind::KwCollate)) { (void)consume(); }
        else if (match_consume(TokenKind::KwCharacter)) {
            match_consume(TokenKind::KwSet);
            (void)match_consume(TokenKind::Eq);
            (void)consume();
        }
        else if (match_consume(TokenKind::KwCharset)) {
            (void)match_consume(TokenKind::Eq);
            (void)consume();
        }
        else if (match(TokenKind::KwOn)) {
            consume(); // ON
            expect(TokenKind::KwUpdate, "UPDATE");
            auto e = parse_expr();
            (void)e;
        }
        else break;
    }
    return def;
}

std::vector<ast::ColumnDef> Parser::parse_column_defs() {
    std::vector<ast::ColumnDef> cols;
    expect(TokenKind::LParen, "(");
    while (!match(TokenKind::RParen)) {
        // 表级约束: PRIMARY KEY(a,b), FOREIGN KEY(a) REFERENCES t(b), CONSTRAINT ...
        if (match_consume(TokenKind::KwPrimary)) {
            expect(TokenKind::KwKey, "KEY");
            expect(TokenKind::LParen, "(");
            // 收集列名 — 标记这些列为 PK
            std::vector<std::string> pk_cols;
            do { pk_cols.push_back(kw_or_ident()); } while (match_consume(TokenKind::Comma));
            expect(TokenKind::RParen, ")");
            // 暂时存到第一列的 is_primary_key 上;后面在 parse_create_table 里处理
            // (简化:我们让 create_table 处理)
            cols.push_back(ast::ColumnDef{});
            cols.back().name = "__pk__";
            cols.back().is_primary_key = true;
            cols.back().default_pk_cols = pk_cols;
        } else if (match_consume(TokenKind::KwForeign)) {
            // 表级 FOREIGN KEY(a) REFERENCES t(b) [ON DELETE/UPDATE ...]
            // 引擎暂不强制外键 —— 解析并忽略,保证 MySQL 风格 DDL 可建表
            expect(TokenKind::KwKey, "KEY");
            expect(TokenKind::LParen, "(");
            do { (void)kw_or_ident(); } while (match_consume(TokenKind::Comma));
            expect(TokenKind::RParen, ")");
            expect(TokenKind::KwReferences, "REFERENCES");
            (void)kw_or_ident();                       // 目标表(可带 db. 前缀)
            if (match_consume(TokenKind::Dot)) (void)kw_or_ident();
            if (match_consume(TokenKind::LParen)) {
                do { (void)kw_or_ident(); } while (match_consume(TokenKind::Comma));
                expect(TokenKind::RParen, ")");
            }
            // ON DELETE / ON UPDATE 动作 (CASCADE / RESTRICT / SET NULL / NO ACTION)
            while (match_consume(TokenKind::KwOn)) {
                if (!match_consume(TokenKind::KwDelete) && !match_consume(TokenKind::KwUpdate)) {
                    throw ParseError(peek().line, peek().col, "expected DELETE or UPDATE after ON");
                }
                // 动作子句没有专用关键字 —— 直接吞到逗号/右括号为止
                while (!match(TokenKind::Comma) && !match(TokenKind::RParen) && !match(TokenKind::Eof))
                    consume();
            }
        } else if (match(TokenKind::KwKey) || match(TokenKind::KwIndex)) {
            // 表级 KEY (col...) / INDEX (col...) —— 非唯一索引,引擎暂不强制,解析并忽略
            consume();
            if (match(TokenKind::Ident) || match(TokenKind::QuotedIdent)) (void)kw_or_ident(); // 可选索引名
            expect(TokenKind::LParen, "(");
            do { (void)kw_or_ident(); } while (match_consume(TokenKind::Comma));
            expect(TokenKind::RParen, ")");
        } else if (match(TokenKind::KwUnique)) {
            // 表级 UNIQUE (col...) / UNIQUE KEY [name] (col...) —— 解析并忽略
            consume();
            match_consume(TokenKind::KwKey);
            if (match(TokenKind::Ident) || match(TokenKind::QuotedIdent)) (void)kw_or_ident();
            expect(TokenKind::LParen, "(");
            do { (void)kw_or_ident(); } while (match_consume(TokenKind::Comma));
            expect(TokenKind::RParen, ")");
        } else if (match(TokenKind::KwCheck)) {
            // 表级 CHECK (expr) —— 解析并忽略(吞到右括号)
            consume();
            expect(TokenKind::LParen, "(");
            int depth = 1;
            while (depth > 0 && !match(TokenKind::Eof)) {
                TokenKind k = consume().kind;
                if (k == TokenKind::LParen) ++depth;
                else if (k == TokenKind::RParen) --depth;
            }
        } else if (match_consume(TokenKind::KwConstraint)) {
            // CONSTRAINT name PRIMARY KEY/UNIQUE/FOREIGN KEY ... —— 跳过名字后按对应约束处理
            (void)kw_or_ident();
            if (match_consume(TokenKind::KwPrimary)) {
                expect(TokenKind::KwKey, "KEY");
                expect(TokenKind::LParen, "(");
                std::vector<std::string> pk_cols;
                do { pk_cols.push_back(kw_or_ident()); } while (match_consume(TokenKind::Comma));
                expect(TokenKind::RParen, ")");
                cols.push_back(ast::ColumnDef{});
                cols.back().name = "__pk__";
                cols.back().is_primary_key = true;
                cols.back().default_pk_cols = pk_cols;
            } else if (match_consume(TokenKind::KwForeign)) {
                expect(TokenKind::KwKey, "KEY");
                expect(TokenKind::LParen, "(");
                do { (void)kw_or_ident(); } while (match_consume(TokenKind::Comma));
                expect(TokenKind::RParen, ")");
                expect(TokenKind::KwReferences, "REFERENCES");
                (void)kw_or_ident();
                if (match_consume(TokenKind::Dot)) (void)kw_or_ident();
                if (match_consume(TokenKind::LParen)) {
                    do { (void)kw_or_ident(); } while (match_consume(TokenKind::Comma));
                    expect(TokenKind::RParen, ")");
                }
                while (match_consume(TokenKind::KwOn)) {
                    if (!match_consume(TokenKind::KwDelete) && !match_consume(TokenKind::KwUpdate)) {
                        throw ParseError(peek().line, peek().col, "expected DELETE or UPDATE after ON");
                    }
                    while (!match(TokenKind::Comma) && !match(TokenKind::RParen) && !match(TokenKind::Eof))
                        consume();
                }
            } else {
                throw ParseError(peek().line, peek().col, "unsupported CONSTRAINT type");
            }
        } else {
            cols.push_back(parse_column_def());
        }
        if (!match_consume(TokenKind::Comma)) break;
    }
    expect(TokenKind::RParen, ")");
    return cols;
}

ast::StmtPtr Parser::parse_create_table() {
    // CREATE 已在 parse_top 里 consume 掉
    auto stmt = std::make_unique<ast::CreateTableStmt>();
    if (match_consume(TokenKind::KwTemporary)) stmt->temporary = true;
    expect(TokenKind::KwTable, "TABLE");

    if (match_consume(TokenKind::KwIf) && match_consume(TokenKind::KwNot) && match_consume(TokenKind::KwExists)) {
        stmt->if_not_exists = true;
    }
    stmt->table_name = parse_table_ref();

    // CREATE TABLE ... LIKE src
    if (match_consume(TokenKind::KwLike)) {
        stmt->like_table = parse_table_ref();
        skip_ddl_options();
        auto r = std::make_unique<ast::Statement>();
        r->kind = ast::StmtKind::CreateTable;
        r->create_table_ = std::move(stmt);
        return r;
    }

    // CREATE TABLE ... AS SELECT ...
    if (match_consume(TokenKind::KwAs)) {
        if (match(TokenKind::KwSelect)) stmt->select_source = parse_select();
        skip_ddl_options();
        auto r = std::make_unique<ast::Statement>();
        r->kind = ast::StmtKind::CreateTable;
        r->create_table_ = std::move(stmt);
        return r;
    }

    auto cols = parse_column_defs();
    // 把表级 PRIMARY KEY 转成列级
    std::vector<std::string> table_pk;
    auto it = cols.begin();
    while (it != cols.end()) {
        if (it->is_primary_key && it->name == "__pk__") {
            table_pk = it->default_pk_cols;
            it = cols.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& c : cols) {
        for (auto& pkc : table_pk) {
            if (_stricmp(c.name.c_str(), pkc.c_str()) == 0) {
                c.is_primary_key = true; c.nullable = false;
            }
        }
    }
    if (table_pk.empty()) {
        // 从列级推导
        for (auto& c : cols) {
            if (c.is_primary_key) stmt->primary_key.push_back({ c.name });
        }
    } else {
        stmt->primary_key.push_back(table_pk);
    }
    stmt->columns = std::move(cols);

    // 表选项:捕获 AUTO_INCREMENT=n,其余跳过。
    // mysqldump 常写成 ENGINE=InnoDB AUTO_INCREMENT=3 ...,不能假设 AUTO_INCREMENT 必须是第一个选项。
    while (true) {
        Token t = peek();
        if (t.kind == TokenKind::Eof || t.kind == TokenKind::Error ||
            t.kind == TokenKind::Semi) break;
        if (t.kind == TokenKind::KwAutoIncrement) {
            consume();
            match_consume(TokenKind::Eq);
            if (match(TokenKind::Number)) stmt->auto_increment_start = consume().int_value;
        } else {
            consume();
        }
    }

    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::CreateTable;
    r->create_table_ = std::move(stmt);
    return r;
}

// 为了让 __pk__ 里能存列名列表,我们需要给 ColumnDef 加个字段
// 已在 ast.h 漏写,这里动态加?其实应该改 ast.h。
// 这里假设 ast.h 的 ColumnDef 里有 default_pk_cols;没有就临时变通 — 后面调整。
// 为避免重构,重新在 parse_create_table 里处理表级 PK。
// 让我重写 parse_column_defs,用一个单独输出处理表级约束。

// 重写 parse_column_defs 成能同时返回:列 + 表级 PK 列表
// 但改动有点多,先用变通:我们加成员,后面改 ast.h。
// 上面代码假设 ColumnDef 有 default_pk_cols,如果编译不过再改。

ast::StmtPtr Parser::parse_drop_table() {
    // DROP 已在 parse_top 里 consume 掉
    expect(TokenKind::KwTable, "TABLE");
    auto stmt = std::make_unique<ast::DropTableStmt>();
    if (match_consume(TokenKind::KwIf) && match_consume(TokenKind::KwExists)) {
        stmt->if_exists = true;
    }
    stmt->table_name = parse_table_ref();
    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::DropTable;
    r->drop_table_ = std::move(stmt);
    return r;
}

ast::StmtPtr Parser::parse_truncate() {
    consume(); // TRUNCATE
    match_consume(TokenKind::KwTable);
    auto stmt = std::make_unique<ast::TruncateStmt>();
    stmt->table_name = parse_table_ref();
    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::TruncateTable;
    r->truncate_ = std::move(stmt);
    return r;
}

ast::StmtPtr Parser::parse_alter_table() {
    consume(); // ALTER
    expect(TokenKind::KwTable, "TABLE");
    auto stmt = std::make_unique<ast::AlterTableStmt>();
    stmt->table_name = parse_table_ref();
    if (match_consume(TokenKind::KwAdd)) {
        match_consume(TokenKind::KwColumn);  // COLUMN 可选
        stmt->column = parse_column_def();
    } else {
        auto t = peek();
        throw ParseError(t.line, t.col, "only ALTER TABLE ... ADD COLUMN is supported");
    }
    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::AlterTable;
    r->alter_table_ = std::move(stmt);
    return r;
}

ast::StmtPtr Parser::parse_rename_table() {
    consume(); // RENAME
    expect(TokenKind::KwTable, "TABLE");
    auto stmt = std::make_unique<ast::RenameTableStmt>();
    stmt->from_table = parse_table_ref();
    expect(TokenKind::KwTo, "TO");
    stmt->to_table = parse_table_ref();
    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::RenameTable;
    r->rename_table_ = std::move(stmt);
    return r;
}

ast::StmtPtr Parser::parse_create_index() {
    // CREATE 已 consume;当前在 INDEX 或 UNIQUE
    auto stmt = std::make_unique<ast::CreateIndexStmt>();
    if (match_consume(TokenKind::KwUnique)) stmt->unique = true;
    expect(TokenKind::KwIndex, "INDEX");
    stmt->index_name = kw_or_ident();
    expect(TokenKind::KwOn, "ON");
    stmt->table_name = parse_table_ref();
    expect(TokenKind::LParen, "(");
    do { stmt->columns.push_back(kw_or_ident()); } while (match_consume(TokenKind::Comma));
    expect(TokenKind::RParen, ")");
    skip_ddl_options();
    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::CreateIndex;
    r->create_index_ = std::move(stmt);
    return r;
}

ast::StmtPtr Parser::parse_create_view() {
    // CREATE 已 consume;当前在 VIEW
    consume(); // VIEW
    auto stmt = std::make_unique<ast::CreateViewStmt>();
    stmt->view_name = parse_table_ref();
    if (match_consume(TokenKind::KwAs)) {
        if (match(TokenKind::KwSelect) || match(TokenKind::KwWith))
            stmt->query = parse_select();
    }
    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::CreateView;
    r->create_view_ = std::move(stmt);
    return r;
}

ast::StmtPtr Parser::parse_use() {
    consume();
    auto stmt = std::make_unique<ast::UseStmt>();
    stmt->database_name = kw_or_ident();
    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::Use;
    r->use_ = std::move(stmt);
    return r;
}

// DESCRIBE [db.]tbl —— 等价 SHOW COLUMNS FROM
ast::StmtPtr Parser::parse_describe() {
    consume(); // DESCRIBE / DESC
    auto stmt = std::make_unique<ast::ShowStmt>();
    stmt->kind = ast::ShowStmt::Kind::Columns;
    std::string first = kw_or_ident();
    if (match_consume(TokenKind::Dot)) {
        stmt->db_name = first;
        stmt->table_or_pattern = kw_or_ident();
    } else {
        stmt->table_or_pattern = first;
    }
    // DESCRIBE FROM db tbl (MySQL 语法顺序:DESCRIBE tbl FROM db)
    if (match_consume(TokenKind::KwFrom)) {
        stmt->db_name = kw_or_ident();
    }
    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::Show;
    r->show_ = std::move(stmt);
    return r;
}

ast::StmtPtr Parser::parse_show() {
    consume(); // SHOW
    auto stmt = std::make_unique<ast::ShowStmt>();

    // 可选 GLOBAL / SESSION (对 STATUS / VARIABLES 用)
    bool global_or_session = false;
    if (match_consume(TokenKind::KwGlobal) || match_consume(TokenKind::KwSession))
        global_or_session = true;  // 记录但 ShowStmt 里没字段,忽略

    Token t = peek();
    // SHOW [FULL] TABLES
    bool full = false;
    if (match_consume(TokenKind::KwFull))
        full = true;
    if (match_consume(TokenKind::KwTables)) {
        stmt->kind = ast::ShowStmt::Kind::Tables;
        stmt->full = full;
        if (match_consume(TokenKind::KwFrom) || match_consume(TokenKind::KwIn)) {
            stmt->table_or_pattern = kw_or_ident();
        }
        // MySQL: SHOW [FULL] TABLES [FROM db] [LIKE 'pat' | WHERE col='pat']
        // 没有这一句, DBeaver 的 `WHERE Tables_in_default = 'NewTable'` 会被
        // parse_all() 当成下一条语句并抛 1064 unexpected start of statement: 'WHERE'。
        if (match_consume(TokenKind::KwLike) || match_consume(TokenKind::KwWhere)) {
            auto e = parse_expr();
            (void)first_string_literal(*e, stmt->filter_pattern);
        }
    } else if (match_consume(TokenKind::KwDatabases) || match_consume(TokenKind::KwSchemas)) {
        stmt->kind = ast::ShowStmt::Kind::Databases;
    } else if (match_consume(TokenKind::KwColumns) || match_consume(TokenKind::KwFields)) {
        stmt->kind = ast::ShowStmt::Kind::Columns;
        expect(TokenKind::KwFrom, "FROM");
        // 支持限定名 db.tbl(含反引号)与 tbl FROM db 两种形式
        std::string first = kw_or_ident();
        if (match_consume(TokenKind::Dot)) {
            stmt->db_name = first;
            stmt->table_or_pattern = kw_or_ident();
        } else {
            stmt->table_or_pattern = first;
        }
        if (match_consume(TokenKind::KwFrom)) {
            stmt->db_name = kw_or_ident();
        }
    } else if (match_consume(TokenKind::KwCreate)) {
        auto nt = peek();
        if (match_consume(TokenKind::KwTable)) {
            stmt->kind = ast::ShowStmt::Kind::CreateTable;
            // 可选 db.table
            std::string first = kw_or_ident();
            if (match_consume(TokenKind::Dot)) {
                stmt->db_name = first;
                stmt->table_or_pattern = kw_or_ident();
            } else {
                stmt->table_or_pattern = first;
            }
        } else if (match_consume(TokenKind::KwDatabase) || match_consume(TokenKind::KwSchema)) {
            stmt->kind = ast::ShowStmt::Kind::CreateDatabase;
            stmt->table_or_pattern = kw_or_ident();
        } else {
            throw ParseError(nt.line, nt.col, fmt::format("expected TABLE or DATABASE after SHOW CREATE, got '{}'", nt.text));
        }
    } else if (match_consume(TokenKind::KwStatus)) {
        stmt->kind = ast::ShowStmt::Kind::Status;
    } else if (match_consume(TokenKind::KwVariables)) {
        stmt->kind = ast::ShowStmt::Kind::Variables;
        if (match_consume(TokenKind::KwLike)) {
            auto t = consume();
            // LIKE pattern 可能是字符串字面量或标识符
            if (t.kind == TokenKind::String) stmt->table_or_pattern = t.text;
            else if (t.kind == TokenKind::Ident) stmt->table_or_pattern = t.text;
        }
    } else if (match_consume(TokenKind::KwTable)) {
        // SHOW TABLE STATUS [FROM db] [LIKE 'pat'] —— MySQL 元数据客户端常用
        expect(TokenKind::KwStatus, "STATUS");
        stmt->kind = ast::ShowStmt::Kind::TableStatus;
        if (match_consume(TokenKind::KwFrom) || match_consume(TokenKind::KwIn)) {
            stmt->db_name = kw_or_ident();
        }
        if (match_consume(TokenKind::KwLike)) {
            auto lt = consume();
            if (lt.kind == TokenKind::String || lt.kind == TokenKind::Ident)
                stmt->table_or_pattern = lt.text;
        }
    } else if (match_consume(TokenKind::KwIndex) || match_consume(TokenKind::KwKeys)) {
        // SHOW INDEX FROM tbl [FROM db] / SHOW KEYS FROM tbl
        // 支持限定名 db.tbl(含反引号)
        stmt->kind = ast::ShowStmt::Kind::Index;
        expect(TokenKind::KwFrom, "FROM");
        std::string first = kw_or_ident();
        if (match_consume(TokenKind::Dot)) {
            stmt->db_name = first;
            stmt->table_or_pattern = kw_or_ident();
        } else {
            stmt->table_or_pattern = first;
        }
        if (match_consume(TokenKind::KwFrom)) {
            stmt->db_name = kw_or_ident();
        }
    } else if (match_consume(TokenKind::KwEngines)) {
        stmt->kind = ast::ShowStmt::Kind::Engines;
    } else if (match_consume(TokenKind::KwPlugins)) {
        stmt->kind = ast::ShowStmt::Kind::Plugins;
    } else if (match_consume(TokenKind::KwCharset)) {
        stmt->kind = ast::ShowStmt::Kind::Charset;
    } else if (match_consume(TokenKind::KwCharacter)) {
        // SHOW CHARACTER SET —— 与 SHOW CHARSET 等价
        expect(TokenKind::KwSet, "SET");
        stmt->kind = ast::ShowStmt::Kind::Charset;
    } else if (match_consume(TokenKind::KwCollation)) {
        stmt->kind = ast::ShowStmt::Kind::Collation;
    } else if (match_consume(TokenKind::KwProcesslist)) {
        stmt->kind = ast::ShowStmt::Kind::ProcessList;
    } else if (match_consume(TokenKind::KwTriggers)) {
        // SHOW TRIGGERS [FROM db] [WHERE expr] —— SQLTiny 无触发器,返回空结果集
        stmt->kind = ast::ShowStmt::Kind::Triggers;
        if (match_consume(TokenKind::KwFrom) || match_consume(TokenKind::KwIn)) {
            stmt->db_name = kw_or_ident();
        }
        if (match_consume(TokenKind::KwWhere)) {
            // WHERE 过滤对空结果集无意义,解析后丢弃
            (void)parse_expr();
        }
    } else if (match_consume(TokenKind::KwWarnings) || match_consume(TokenKind::KwErrors)) {
        stmt->kind = ast::ShowStmt::Kind::Warnings;
    } else {
        throw ParseError(t.line, t.col, fmt::format("unsupported SHOW '{}'", t.text));
    }
    (void)global_or_session;

    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::Show;
    r->show_ = std::move(stmt);
    return r;
}

ast::StmtPtr Parser::parse_create_database() {
    // CREATE 已在 parse_top 里 consume 掉,这里 consume DATABASE | SCHEMA
    match_consume(TokenKind::KwDatabase) || match_consume(TokenKind::KwSchema);
    auto stmt = std::make_unique<ast::CreateDatabaseStmt>();
    if (match_consume(TokenKind::KwIf) && match_consume(TokenKind::KwNot) && match_consume(TokenKind::KwExists)) {
        stmt->if_not_exists = true;
    }
    stmt->database_name = kw_or_ident();
    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::CreateDatabase;
    r->create_database_ = std::move(stmt);
    skip_ddl_options();   // DEFAULT CHARACTER SET / DEFAULT COLLATE 等 schema 选项
    return r;
}

ast::StmtPtr Parser::parse_drop_database() {
    // DROP 已在 parse_top 里 consume 掉,这里 consume DATABASE | SCHEMA
    match_consume(TokenKind::KwDatabase) || match_consume(TokenKind::KwSchema);
    auto stmt = std::make_unique<ast::DropDatabaseStmt>();
    if (match_consume(TokenKind::KwIf) && match_consume(TokenKind::KwExists)) {
        stmt->if_exists = true;
    }
    stmt->database_name = kw_or_ident();
    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::DropDatabase;
    r->drop_database_ = std::move(stmt);
    return r;
}

ast::StmtPtr Parser::parse_set() {
    // SET 语句整条扫到分号/Eof:识别 AUTOCOMMIT / 隔离级别,其余兼容忽略
    consume(); // SET
    std::vector<std::string> toks;
    while (true) {
        Token t = peek();
        if (t.kind == TokenKind::Eof || t.kind == TokenKind::Semi) break;
        toks.push_back(upper_copy(t.text));
        consume();
    }

    auto set = std::make_unique<ast::SetStmt>();
    bool has_isolation = token_any(toks, "ISOLATION") || token_any(toks, "TX_ISOLATION");

    if (token_any(toks, "AUTOCOMMIT")) {
        set->kind = ast::SetStmt::Kind::AutoCommit;
        set->autocommit_value = true;
        // 取 '=' 之后的第一个值;没有 '=' 就取最后一个 token
        size_t from = 0;
        for (size_t i = 0; i < toks.size(); ++i) if (toks[i] == "=") { from = i + 1; break; }
        if (from == 0) from = toks.empty() ? 0 : toks.size() - 1;
        if (from < toks.size()) {
            auto& v = toks[from];
            set->autocommit_value = !(v == "0" || v == "OFF" || v == "FALSE");
        }
    } else if (has_isolation) {
        int lvl = isolation_from_tokens(toks);
        if (lvl) {
            set->kind = ast::SetStmt::Kind::IsolationLevel;
            set->isolation_level = lvl;
            // SET SESSION/GLOBAL ... 或 SET tx_isolation=... 影响会话默认;
            // 只有裸 SET TRANSACTION ISOLATION LEVEL ... 才只影响下一个事务
            bool explicit_txn = std::find(toks.begin(), toks.end(), "TRANSACTION") != toks.end();
            bool session_scope = std::find(toks.begin(), toks.end(), "SESSION") != toks.end()
                              || std::find(toks.begin(), toks.end(), "GLOBAL") != toks.end()
                              || token_any(toks, "@@SESSION.");
            set->session_default = session_scope || !explicit_txn;
        }
    }

    auto r = std::make_unique<ast::Statement>();
    r->kind = ast::StmtKind::Set;
    r->set_ = std::move(set);
    return r;
}

} // namespace sqltiny::parser
