// VGEmu core — TJS2 脚本语言前端（词法 / 语法 / AST）
// 说明：KiriKiri 引擎的脚本是 TJS2（文本形式，UTF-16LE/UTF-8/Shift-JIS 编码）。
// 本模块先实现词法分析与语法分析（生成 AST 并支持调试转储），供后续解释器与 KAG3 宿主对象使用。
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace vgemu {
struct VgemuConfig;  // game_config.h
namespace tjs2 {

struct TjsError {
    std::string message;
    int line = 0;
};

enum class Tok {
    End,
    Ident, IntLit, RealLit, StrLit,
    // keywords
    KwVar, KwFunction, KwClass, KwExtends, KwProperty, KwGetter, KwSetter, KwStatic,
    KwIf, KwElse, KwWhile, KwDo, KwFor, KwIn, KwSwitch, KwCase, KwDefault,
    KwBreak, KwContinue, KwReturn, KwTry, KwCatch, KwFinally, KwThrow,
    KwNew, KwDelete, KwTypeof, KwInstanceof, KwIsvalid, KwIncontextof,
    KwThis, KwSuper, KwGlobal, KwTrue, KwFalse, KwNull, KwWith, KwConst, KwVoid, KwInvalidate,
    // operators / punctuation
    LParen, RParen, LBracket, RBracket, LBrace, RBrace,
    Dot, Comma, Semicolon, Colon, Question,
    Plus, Minus, Star, Slash, Percent,
    Amp, Pipe, Caret, Tilde, Bang, AmpAmp, PipePipe,
    Shl, Shr, UShr,
    Lt, Gt, Le, Ge, Eq, Ne, StrictEq, StrictNe,
    Assign, PlusAssign, MinusAssign, StarAssign, SlashAssign, PercentAssign,
    AmpAssign, PipeAssign, CaretAssign, ShlAssign, ShrAssign, UShrAssign,
    PlusPlus, MinusMinus,
    OctetLit, Hash, Dollar, FatArrow, Ellipsis, Backslash, BackslashAssign, LogAndAssign, LogOrAssign,
    RegexLit, Swap,
};

struct Token {
    Tok kind = Tok::End;
    std::string text;   // 标识符 / 字符串值 / 数字原文
    double num = 0.0;
    int line = 1;
    bool interp = false;  // @"..." 插值字符串
    std::string flags;    // 正则字面量修饰符（g/i/m/s 等）
};

// 脚本文本解码：UTF-16LE/BE BOM → UTF-8；UTF-8 BOM → UTF-8；否则按 CP932 转 UTF-8
std::string decode_script_text(const std::vector<uint8_t>& raw);
// game_config 外置编码接入：设置后 decode_script_text 对无 BOM 的脚本按显式编码严格解码
//（由 KrkrEngine::start 在每次启动时设置/清除；nullptr = 自动检测）。
void set_script_text_config(const VgemuConfig* cfg);

class Lexer {
public:
    explicit Lexer(const std::string& utf8_src);
    std::vector<Token> tokenize();  // 失败抛 TjsError

private:
    const std::string& src_;
    size_t p_ = 0;
    int line_ = 1;
    bool starts_with(const char* s) const;
    void skip_ws_comments();
    Token read_number();
    Token read_string(char quote);
    Token read_ident();
};

// ---------------- AST ----------------
struct Expr;
struct Stmt;
using ExprPtr = std::shared_ptr<Expr>;
using StmtPtr = std::shared_ptr<Stmt>;

struct Expr {
    enum class Kind {
        IntLit, RealLit, StrLit, OctetLit, Ident, This, Super, Global, True, False, Null,
        ArrayLit, DictLit,        // [a,b] / %[k: v]
        FuncExpr,                 // function (args) { body }
        Unary,                    // op operand
        Postfix,                  // operand ++/--
        Binary,                   // a op b
        Logical,                  // a && b / a || b
        Assign,                   // target op= value
        Ternary,                  // c ? a : b
        Call,                     // callee(args)
        Member,                   // obj.name / obj[expr]
        New,                      // new callee(args)
        InContextOf,              // expr incontextof expr
        Delete,                   // delete expr
        IsValid,                  // isvalid expr
        TypeOf,                   // typeof expr
        Omit,                     // ...（省略实参：调用基类方法时传递当前函数的全部参数）
        Context,                  // .（当前上下文对象：with / incontextof 的作用对象）
        RegexLit,                 // /pattern/flags
        Swap,                     // a <-> b
        Eval,                     // expr!（求值）
        Cast,                     // int/real/string 类型转换
        Spread,                   // expr*（调用实参展开：数组元素逐个作为实参）
    };
    Kind kind = Kind::Null;
    int line = 0;
    bool interp = false;     // 插值字符串
    std::string text;        // ident/string/op
    std::string flags;       // RegexLit 修饰符
    double num = 0.0;
    std::vector<ExprPtr> items;   // args / elements / dict keys / dict values(交错: k0,v0,k1,v1)
    std::vector<std::string> params;  // FuncExpr 参数
    std::vector<ExprPtr> param_defaults;  // 参数默认值表达式（与 params 对齐，可为空）
    std::vector<StmtPtr> body;    // FuncExpr 函数体
};

struct ClassMember {
    bool is_static = false;
    enum class Kind { Var, Function, Property, Stmt } kind = Kind::Var;
    std::string name;
    int line = 0;
    ExprPtr init;                 // Var: 初始值; Property: 默认值
    std::vector<std::string> params;  // Function 参数
    std::vector<ExprPtr> param_defaults;  // 参数默认值
    std::vector<StmtPtr> body;        // Function 函数体
    // property getter/setter
    std::vector<StmtPtr> getter_body;
    std::vector<StmtPtr> setter_body;
    std::string setter_param;
    bool has_getter = false, has_setter = false;
};

struct Stmt {
    enum class Kind {
        Block, VarDecl, Expr, If, While, DoWhile, For, ForIn, Switch,
        Break, Continue, Return, Throw, Try, FuncDecl, ClassDecl, Empty, With, PropertyDecl,
    };
    Kind kind = Kind::Empty;
    int line = 0;
    std::vector<StmtPtr> body;    // Block / Try 的 try 块 / If 的 then ...
    std::vector<StmtPtr> body2;   // If 的 else / Try 的 finally / Switch 的 case 体(展开在 cases 里)
    std::vector<StmtPtr> body3;   // Try 的 catch
    ExprPtr expr;                 // 条件 / 表达式 / 返回值 / for-in 对象
    ExprPtr expr2;                // for 的增量 / for-in 无
    ExprPtr expr3;                // for 的步进
    // 变量声明列表: name, init
    std::vector<std::pair<std::string, ExprPtr>> decls;
    std::vector<std::string> params;   // FuncDecl
    std::vector<ExprPtr> param_defaults;  // FuncDecl 参数默认值
    std::string name;                  // FuncDecl / ClassDecl / ForIn 变量名 / catch 变量名
    ExprPtr base;                      // ClassDecl extends（第一个基类）
    std::vector<ExprPtr> bases;        // ClassDecl 全部基类（多继承）
    std::vector<ClassMember> members;  // ClassDecl
    // Switch
    struct Case { ExprPtr value; bool is_default = false; std::vector<StmtPtr> stmts; };
    std::vector<Case> cases;
};

struct Script {
    std::vector<StmtPtr> body;
    size_t token_count = 0;
};

class Parser {
public:
    explicit Parser(std::vector<Token> tokens);
    Script parse();  // 失败抛 TjsError
    ExprPtr parse_single_expr();  // 解析单个表达式（KAG 的 exp="..." 求值用）

private:
    std::vector<Token> t_;
    size_t p_ = 0;
    const Token& peek(size_t k = 0) const;
    const Token& next();
    bool check(Tok k, size_t off = 0) const;
    bool match(Tok k);
    const Token& expect(Tok k, const char* what);
    const Token& expect_name(const char* what);  // 标识符或关键字（.for 之类成员名）
    void skip_optional_type();                   // TJS2 可选的 `: 类型名` 注解（运行期忽略类型）
    [[noreturn]] void error(const std::string& msg) const;

    StmtPtr parse_stmt();
    StmtPtr parse_block();
    StmtPtr parse_var_decl(bool need_semi);
    StmtPtr parse_if();
    StmtPtr parse_while();
    StmtPtr parse_do();
    StmtPtr parse_for();
    StmtPtr parse_switch();
    StmtPtr parse_try();
    StmtPtr parse_func_decl();
    StmtPtr parse_class_decl();
    std::vector<StmtPtr> parse_block_body();
    std::vector<std::string> parse_params(std::vector<ExprPtr>* defaults = nullptr);
    std::vector<ClassMember> parse_class_body();
    void parse_property_body(ClassMember& m);

    ExprPtr parse_expr();       // 含逗号（参数/数组里用 parse_assign 单独处理）
    ExprPtr parse_assign();
    ExprPtr parse_ternary();
    ExprPtr parse_incontextof();
    ExprPtr parse_binary(int prec);
    ExprPtr parse_unary();
    ExprPtr parse_postfix();
    ExprPtr parse_primary();
    ExprPtr parse_array_or_dict();
    ExprPtr parse_func_expr();
};

// 解析 UTF-8 TJS2 文本
Script parse_script(const std::string& utf8_src);
// 解析单个表达式（失败抛 TjsError）
ExprPtr parse_expression(const std::string& utf8_src);
// AST 调试转储（缩进文本）
std::string dump_ast(const Script& s);
// 统计节点数（测试用）
size_t count_nodes(const Script& s);

}  // namespace tjs2
}  // namespace vgemu
