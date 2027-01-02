%option noyywrap nounput batch reentrant
%option bison-bridge bison-locations
%option yylineno

%{
    #include <stdio.h>
    #include <stdlib.h>
    #include <string.h>
    #include <ctype.h>
    #include "ast.hpp"
    #include "parser.tab.hpp"

    #define YY_USER_ACTION \
        yylloc->first_line = yylineno; \
        yylloc->last_line = yylineno; \
        yylloc->first_column = yycolumn; \
        yylloc->last_column = yycolumn + yyleng - 1; \
        yycolumn += yyleng;

    extern int sym_type(const char *);

    #define LOAD_STR yylval->stringValue = strdup(yytext)
    static IntLit parse_int_lit(const char* text) {
        IntLit lit{};
        lit.isHexOct = (text[0] == '0' && text[1] != '\0');
        lit.v = (long long)strtoull(text, NULL, 0);
        const char* p = text + strlen(text);
        while (p > text && (p[-1] == 'u' || p[-1] == 'U' || p[-1] == 'l' || p[-1] == 'L')) {
            --p;
            if (*p == 'u' || *p == 'U') lit.isUnsigned = true;
            else lit.longness++;
        }
        return lit;
    }
    static int parse_escape(const char** pp) {
        const char* p = *pp;  /* points after the backslash */
        int v;
        switch (*p) {
            case 'n': v = '\n'; ++p; break;
            case 't': v = '\t'; ++p; break;
            case 'r': v = '\r'; ++p; break;
            case 'a': v = '\a'; ++p; break;
            case 'b': v = '\b'; ++p; break;
            case 'f': v = '\f'; ++p; break;
            case 'v': v = '\v'; ++p; break;
            case '\\': v = '\\'; ++p; break;
            case '\'': v = '\''; ++p; break;
            case '"': v = '"'; ++p; break;
            case '?': v = '?'; ++p; break;
            case 'x': {
                ++p; v = 0;
                while (isxdigit((unsigned char)*p)) {
                    v = v * 16 + (isdigit((unsigned char)*p) ? *p - '0' : (tolower((unsigned char)*p) - 'a' + 10));
                    ++p;
                }
                break;
            }
            default:
                if (*p >= '0' && *p <= '7') {
                    v = 0;
                    for (int k = 0; k < 3 && *p >= '0' && *p <= '7'; ++k, ++p) v = v * 8 + (*p - '0');
                } else {
                    v = (unsigned char)*p; ++p;
                }
                break;
        }
        *pp = p;
        return v;
    }
    #define LOAD_INT yylval->iVal = parse_int_lit(yytext)
    #define LOAD_CHAR do { \
        const char* p = yytext; \
        while (*p && *p != '\'') ++p; \
        if (*p == '\'') ++p; \
        IntLit lit{}; lit.isChar = true; \
        if (*p == '\\') { ++p; lit.v = (signed char)parse_escape(&p); } \
        else { lit.v = (signed char)*p; } \
        yylval->iVal = lit; \
    } while (0)
    #define LOAD_FLOAT do { \
        bool single = yytext[yyleng - 1] == 'f' || yytext[yyleng - 1] == 'F'; \
        yylval->fVal = new ConstantF(single ? strtof(yytext, nullptr) : strtod(yytext, nullptr), single); \
    } while (0)

    static bool is_ident_ch(int c) { return isalnum((unsigned char)c) || c == '_'; }
    static const char* find_attr_word(const std::string& s, const char* w) {
        std::string b1 = w;
        std::string b2 = std::string("__") + w + "__";
        for (const auto& pat : {b2, b1}) {
            size_t pos = 0;
            while ((pos = s.find(pat, pos)) != std::string::npos) {
                bool okL = (pos == 0 || !is_ident_ch(s[pos - 1]));
                bool okR = (pos + pat.size() >= s.size() || !is_ident_ch(s[pos + pat.size()]));
                if (okL && okR) return s.c_str() + pos + pat.size();
                pos += pat.size();
            }
        }
        return nullptr;
    }
    static long long eval_simple_int(const char** pp) {
        auto skip = [&]() { while (**pp && isspace((unsigned char)**pp)) ++(*pp); };
        auto atom = [&](auto& self) -> long long {
            skip();
            if (**pp == '(') { ++(*pp); long long v = self(self); skip(); if (**pp == ')') ++(*pp); return v; }
            if (**pp == '+') { ++(*pp); return self(self); }
            if (**pp == '-') { ++(*pp); return -self(self); }
            char* end = nullptr;
            long long v = strtoll(*pp, &end, 0);
            if (end && end != *pp) {
                *pp = end;
                while (**pp == 'u' || **pp == 'U' || **pp == 'l' || **pp == 'L') ++(*pp);
            }
            return v;
        };
        auto expr = [&](auto& self) -> long long {
            long long lhs = atom(self);
            for (;;) {
                skip();
                if ((*pp)[0] == '<' && (*pp)[1] == '<') { *pp += 2; lhs <<= atom(self); }
                else if ((*pp)[0] == '>' && (*pp)[1] == '>') { *pp += 2; lhs >>= atom(self); }
                else if (**pp == '*') { ++(*pp); lhs *= atom(self); }
                else if (**pp == '+') { ++(*pp); lhs += atom(self); }
                else if (**pp == '-') { ++(*pp); lhs -= atom(self); }
                else break;
            }
            return lhs;
        };
        return expr(expr);
    }
%}

nonzero     [1-9]
digit       [0-9]
octdigit    [0-7]
hexdigit    [a-fA-F0-9]
alpha       [a-zA-Z_]
alnum       [a-zA-Z0-9_]
xX          (0[xX])
uUL         (u|U|L)
ul          (((u|U)(l|L|ll|LL)?)|((l|L|ll|LL)(u|U)?))
uUL8        (u8|u|U|L)
fl          (f|F|l|L)
white       [ \t\v\n\f]
escape      (\\(['"\?\\abfnrtv]|[0-7]{1,3}|x{hexdigit}+))
edigit      ([Ee][+-]?{digit}+)
pdigit      ([Pp][+-]?{digit}+)

decimal     (0|{nonzero}{digit}*){ul}?
octal       0{octdigit}+{ul}?
frac        ({digit}+"."{digit}*|{digit}*"."{digit}+)
float1      {digit}+{edigit}{fl}?
float2      {frac}{edigit}?{fl}?
hex         {xX}{hexdigit}+{ul}?
hexfrac     ({hexdigit}+"."{hexdigit}+|{hexdigit}*"."{hexdigit}+)
floatp1     {xX}{hexdigit}+{pdigit}{fl}?
floatp2     {xX}{hexfrac}{pdigit}{fl}?
char        {uUL}?"'"([^'\\\n]|{escape})+"'"
string      ({uUL8}?\"([^"\\\n]|{escape})*\"{white}*)+
identifier  {alpha}{alnum}*

binary      0[bB][01]+{ul}?

%%

"/*"                                    {
    int c;

    while ((c = yyinput(yyscanner)) != 0) {
        if (c == '*') {
            while ((c = yyinput(yyscanner)) == '*')
                continue;

            if (c == '/')
                goto done;

            if (c == 0)
                break;
        }
    }
    yyerror(yylloc, yyextra, "unterminated comment");
done:
    ;
}
"//".*                                  { /* eat up comment */ }
"auto"                                  { return AUTO; }
"break"                                 { return BREAK; }
"case"                                  { return CASE; }
"char"                                  { return CHAR; }
"const"                                 { return CONST; }
"continue"                              { return CONTINUE; }
"default"                               { return DEFAULT; }
"do"                                    { return DO; }
"double"                                { return DOUBLE; }
"else"                                  { return ELSE; }
"enum"                                  { return ENUM; }
"extern"                                { return EXTERN; }
"float"                                 { return FLOAT; }
"for"                                   { return FOR; }
"goto"                                  { return GOTO; }
"if"                                    { return IF; }
"inline"                                { return INLINE; }
"int"                                   { return INT; }
"long"                                  { return LONG; }
"register"                              { return REGISTER; }
"restrict"                              { return RESTRICT; }
"return"                                { return RETURN; }
"short"                                 { return SHORT; }
"signed"                                { return SIGNED; }
"sizeof"                                { return SIZEOF; }
"static"                                { return STATIC; }
"struct"                                { return STRUCT; }
"switch"                                { return SWITCH; }
"typedef"                               { return TYPEDEF; }
"union"                                 { return UNION; }
"unsigned"                              { return UNSIGNED; }
"void"                                  { return VOID; }
"volatile"                              { return VOLATILE; }
"while"                                 { return WHILE; }
"_Alignas"                              { return ALIGNAS; }
"_Alignof"                              { return ALIGNOF; }
"_Atomic"                               { return ATOMIC; }
"_Bool"                                 { return BOOL; }
"_Complex"                              { return COMPLEX; }
"_Generic"                              { return GENERIC; }
"_Imaginary"                            { return IMAGINARY; }
"_Noreturn"                             { return NORETURN; }
"_Static_assert"                        { return STATIC_ASSERT; }
"_Thread_local"                         { return THREAD_LOCAL; }
"__func__"                              { return FUNC_NAME; }
"__alignof__"                           { return ALIGNOF; }
"__alignof"                             { return ALIGNOF; }
"__inline__"                            { return INLINE; }
"__inline"                              { return INLINE; }
"__restrict__"                          { return RESTRICT; }
"__restrict"                            { return RESTRICT; }
"__volatile__"                          { return VOLATILE; }
"__volatile"                            { return VOLATILE; }
"__const__"                             { return CONST; }
"__const"                               { return CONST; }
"__signed__"                            { return SIGNED; }
"__signed"                              { return SIGNED; }
"__extension__"                         { /* ignore GNU extension marker */ }
("asm"|"__asm__"|"__asm")               { yyerror(yylloc, yyextra, "inline asm is not supported"); return YYerror; }
("__attribute__"|"__attribute")         {
    int c;
    while ((c = yyinput(yyscanner)) != 0 && c != EOF && (c == ' ' || c == '\t' || c == '\n' || c == '\r')) {}
    std::string buf;
    if (c == '(') {
        int depth = 1;
        while (depth > 0 && (c = yyinput(yyscanner)) != 0 && c != EOF) {
            if (c == '(') ++depth;
            else if (c == ')') --depth;
            if (depth > 0) buf.push_back((char)c);
        }
    }
    static const char* const kUnsupported[] = {
        "vector_size", "mode", "alias", "regparm", "fastcall",
        "ms_abi", "naked", "weakref", "transparent_union"
    };
    for (const char* bad : kUnsupported) {
        if (find_attr_word(buf, bad)) {
            yyerror(yylloc, yyextra, "unsupported __attribute__");
            return YYerror;
        }
    }
    if (find_attr_word(buf, "packed")) {
        return ATTR_PACKED;
    }
    if (const char* after = find_attr_word(buf, "aligned")) {
        while (*after && isspace((unsigned char)*after)) ++after;
        long long al = 16;
        if (*after == '(') {
            ++after;
            al = eval_simple_int(&after);
        }
        if (al > 0 && (al & (al - 1)) == 0) {
            IntLit lit{};
            lit.v = al;
            yylval->iVal = lit;
            return ATTR_ALIGNED;
        }
    }
}

{identifier}                            {
    LOAD_STR;
    switch (sym_type(yytext)) {
    case TYPEDEF_NAME:                /* previously defined */
        return TYPEDEF_NAME;
    case ENUMERATION_CONSTANT:        /* previously defined */
        return ENUMERATION_CONSTANT;
    default:                          /* includes undefined */
        return IDENTIFIER;
    }
}

{hex}                                   { LOAD_INT; return I_CONSTANT; }
{decimal}                               { LOAD_INT; return I_CONSTANT; }
{octal}                                 { LOAD_INT; return I_CONSTANT; }
{char}                                  { LOAD_CHAR; return I_CONSTANT; }
{float1} |
{float2} |
{floatp1} |
{floatp2}                               { LOAD_FLOAT; return F_CONSTANT; }
{string}                                { LOAD_STR; return STRING_LITERAL; }

"..."                                   { return ELLIPSIS; }
">>="                                   { return RIGHT_ASSIGN; }
"<<="                                   { return LEFT_ASSIGN; }
"+="                                    { return ADD_ASSIGN; }
"-="                                    { return SUB_ASSIGN; }
"*="                                    { return MUL_ASSIGN; }
"/="                                    { return DIV_ASSIGN; }
"%="                                    { return MOD_ASSIGN; }
"&="                                    { return AND_ASSIGN; }
"^="                                    { return XOR_ASSIGN; }
"|="                                    { return OR_ASSIGN; }
">>"                                    { return RIGHT_OP; }
"<<"                                    { return LEFT_OP; }
"++"                                    { return INC_OP; }
"--"                                    { return DEC_OP; }
"->"                                    { return PTR_OP; }
"&&"                                    { return AND_OP; }
"||"                                    { return OR_OP; }
"<="                                    { return LE_OP; }
">="                                    { return GE_OP; }
"=="                                    { return EQ_OP; }
"!="                                    { return NE_OP; }
";"                                     { return ';'; }
("{"|"<%")                              { return '{'; }
("}"|"%>")                              { return '}'; }
","                                     { return ','; }
":"                                     { return ':'; }
"="                                     { return '='; }
"("                                     { return '('; }
")"                                     { return ')'; }
("["|"<:")                              { return '['; }
("]"|":>")                              { return ']'; }
"."                                     { return '.'; }
"&"                                     { return '&'; }
"!"                                     { return '!'; }
"~"                                     { return '~'; }
"-"                                     { return '-'; }
"+"                                     { return '+'; }
"*"                                     { return '*'; }
"/"                                     { return '/'; }
"%"                                     { return '%'; }
"<"                                     { return '<'; }
">"                                     { return '>'; }
"^"                                     { return '^'; }
"|"                                     { return '|'; }
"?"                                     { return '?'; }
{white}                                 { /* eat up whitespace */ }
.                                       {
    char msg[256];
    snprintf(msg, 256, "unexpected input: %s", yytext);
    yyerror(yylloc, yyextra, msg);
}

%%

int lexer_begin(driver_t *driver)
{
    int rv = yylex_init_extra(driver, &driver->scanner);
    if (rv != 0)
        return rv;

#if DEBUG
    yyset_debug(1, driver->scanner);
#endif

    yyrestart(driver->fd, driver->scanner);

    return 0;
}

int lexer_end(driver_t *driver)
{
    return yylex_destroy(driver->scanner);
}
