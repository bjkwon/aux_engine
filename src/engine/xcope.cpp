#include <iostream>
#include <algorithm>
#include <set>
#include <cctype>
#include <cstring>
#include <filesystem>
#include "AuxScope.h"
#include "AuxScope_exception.h"
#include "AuxeVersion.h"
#include "typecheck.h"
#include "utils.h"
#include <assert.h>
#include <thread>
#include <mutex>
#include <cmath>
#include <limits>

using namespace std;

#define TIME_UNIT_S 1
#define TIME_UNIT_M 2
#define TIME_UNIT_H 4

#ifndef _WIN32
#include <libgen.h>
#define MAX_PATH 256
#endif

int GetFileText(FILE* fp, string& strOut); // utils.cpp
void auxe_close_native_modules(EngineRuntime& runtime); // native_module_loader.cpp

CVar AuxScope::temporal_block_by_ordinal(const CVar& source, uint64_t ordinal, const AstNode* pnode)
{
	if (!source.cell.empty() || !ISTEMPORALG(source.type()))
		throw exception_etc(*this, pnode, "Brace selection requires a cell or mono temporal object.").raise();
	if (source.next)
		throw exception_etc(*this, pnode, "Temporal block selection requires a mono object; use .left or .right first.").raise();
	if (ordinal == 0)
		throw exception_etc(*this, pnode, "Brace index must be a positive integer scalar.").raise();

	const CTimeSeries* selected = &source;
	for (uint64_t current = 1; current < ordinal && selected; ++current)
		selected = selected->chain;
	if (!selected)
	{
		ostringstream out;
		out << "Temporal block index " << ordinal;
		throw exception_range(*this, pnode, out.str(), "").raise();
	}

	CVar result;
	result.CTimeSeries::operator=(static_cast<const CSignal&>(*selected));
	return result;
}

CVar AuxScope::temporal_block_at(const CVar& source, double timepoint, const AstNode* pnode)
{
	if (!source.cell.empty() || !ISTEMPORALG(source.type()))
		throw exception_etc(*this, pnode, "blockat() requires a mono temporal receiver.").raise();
	if (source.next)
		throw exception_etc(*this, pnode, "blockat() requires a mono object; use .left or .right first.").raise();
	if (!std::isfinite(timepoint))
		throw exception_etc(*this, pnode, "blockat() timepoint must be finite.").raise();

	const CTimeSeries* selected = nullptr;
	for (const CTimeSeries* block = &source; block; block = block->chain)
	{
		if (timepoint >= block->tmark && timepoint < block->CSignal::endt())
		{
			if (selected)
				throw exception_etc(*this, pnode, "blockat() timepoint occurs in more than one block.").raise();
			selected = block;
		}
	}
	if (!selected)
		throw exception_etc(*this, pnode, "blockat() timepoint does not occur in any block.").raise();

	CVar result;
	result.CTimeSeries::operator=(static_cast<const CSignal&>(*selected));
	return result;
}

#ifndef _WIN32
static string preferred_relative_base_dir(const vector<string>& auxPaths)
{
	string cwd = get_current_dir();
	if (!cwd.empty() && cwd != DIRMARKERSTR)
		return cwd;
	for (const auto& rawPath : auxPaths)
	{
		if (rawPath.empty() || rawPath == DIRMARKERSTR)
			continue;
		string path = rawPath;
		if (path.back() != DIRMARKER)
			path += DIRMARKER;
		return path;
	}
	const char* home = getenv("HOME");
	if (home && *home)
	{
		string path(home);
		if (!path.empty() && path.back() != DIRMARKER)
			path += DIRMARKER;
		return path;
	}
	return cwd;
}
#endif

static int count_time_unit_bits(int mask)
{
	int out = 0;
	if (mask & TIME_UNIT_S) ++out;
	if (mask & TIME_UNIT_M) ++out;
	if (mask & TIME_UNIT_H) ++out;
	return out;
}

static const int UDF_DECL_REGULAR = 2;
static const int UDF_DECL_STATIC = 3;
static const int UDF_DECL_MEMBER = 4;

static double unit_mask_to_ms_scale(int mask)
{
	if (mask == TIME_UNIT_S) return 1000.;
	if (mask == TIME_UNIT_M) return 60000.;
	if (mask == TIME_UNIT_H) return 3600000.;
	return 1.;
}

static bool is_ident_char(char ch)
{
	unsigned char u = (unsigned char)ch;
	return std::isalnum(u) || ch == '_' || ch == '?';
}

static size_t skip_spaces(const std::string& s, size_t i, size_t end)
{
	while (i < end && (s[i] == ' ' || s[i] == '\t')) ++i;
	return i;
}

static bool starts_with_keyword(const std::string& s, size_t i, size_t end, const char* kw)
{
	const size_t n = strlen(kw);
	if (i + n > end) return false;
	if (i > 0 && is_ident_char(s[i - 1])) return false;
	for (size_t k = 0; k < n; ++k)
	{
		if (std::tolower((unsigned char)s[i + k]) != kw[k]) return false;
	}
	if (i + n < s.size() && is_ident_char(s[i + n])) return false;
	return true;
}

static std::string lower_copy(const std::string& in)
{
	std::string out = in;
	std::transform(out.begin(), out.end(), out.begin(), ::tolower);
	return out;
}

static bool is_reserved_class_member_name(const std::string& name)
{
	return lower_copy(name) == "__class";
}

static bool is_blank_or_comment_line(const std::string& line)
{
	auto t = line;
	trim(t, string(" \t\r"));
	return t.empty() || t.rfind("//", 0) == 0;
}

static std::string strip_line_comment(const std::string& line)
{
	std::string out = line;
	bool in_string = false;
	for (size_t i = 0; i + 1 < out.size(); ++i)
	{
		if (out[i] == '"')
			in_string = !in_string;
		if (!in_string && out[i] == '/' && out[i + 1] == '/')
		{
			out.erase(i);
			break;
		}
	}
	trim(out, string(" \t\r"));
	return out;
}

static bool first_code_line_starts_with_keyword(const std::string& src, const char* keyword)
{
	std::stringstream ss(src);
	std::string line;
	while (std::getline(ss, line))
	{
		trim(line, string(" \t\r"));
		if (line.empty() || line.rfind("//", 0) == 0)
			continue;
		return starts_with_keyword(line, 0, line.size(), keyword);
	}
	return false;
}

static bool line_starts_with_member_function(const std::string& trimmed)
{
	if (!starts_with_keyword(trimmed, 0, trimmed.size(), "member"))
		return false;
	size_t i = skip_spaces(trimmed, 6, trimmed.size());
	return starts_with_keyword(trimmed, i, trimmed.size(), "function");
}

static bool first_code_line_starts_with_member_function(const std::string& src)
{
	std::stringstream ss(src);
	std::string line;
	while (std::getline(ss, line))
	{
		trim(line, string(" \t\r"));
		if (line.empty() || line.rfind("//", 0) == 0)
			continue;
		return line_starts_with_member_function(line);
	}
	return false;
}

static bool parse_member_declaration(const std::string& trimmed, std::string& name, std::string& expr)
{
	std::string work = strip_line_comment(trimmed);
	size_t i = 0;
	if (starts_with_keyword(work, 0, work.size(), "member"))
		i = skip_spaces(work, 6, work.size());
	if (i >= work.size() || !is_ident_char(work[i]) || std::isdigit((unsigned char)work[i]))
		return false;
	size_t name_end = i + 1;
	while (name_end < work.size() && is_ident_char(work[name_end]))
		++name_end;
	name = work.substr(i, name_end - i);
	size_t rest = skip_spaces(work, name_end, work.size());
	if (rest >= work.size())
	{
		expr.clear();
		return !name.empty();
	}
	if (work[rest] != '=')
		return false;
	expr = work.substr(rest + 1);
	trim(name, string(" \t\r"));
	trim(expr, string(" \t\r"));
	return !name.empty();
}

static bool is_block_begin_line(const std::string& trimmed)
{
	const char* kws[] = { "if", "while", "for", "switch", "try", "function", "member", "class" };
	for (auto kw : kws)
	{
		if (starts_with_keyword(trimmed, 0, trimmed.size(), kw))
			return true;
	}
	return false;
}

static bool is_end_line(const std::string& trimmed)
{
	return starts_with_keyword(trimmed, 0, trimmed.size(), "end");
}

static bool extract_method_name_from_header(const std::string& header_rest, std::string& out_method_lower)
{
	// Supports: "out=foo(a,b)" or "foo(a,b)" (vector LHS also works via the last '=' rule).
	size_t p = header_rest.find('(');
	std::string prefix = (p == std::string::npos) ? header_rest : header_rest.substr(0, p);
	trim(prefix, string(" \t\r"));
	if (prefix.empty()) return false;
	size_t eq = prefix.rfind('=');
	std::string name = (eq == std::string::npos) ? prefix : prefix.substr(eq + 1);
	trim(name, string(" \t\r"));
	if (name.empty()) return false;
	out_method_lower = lower_copy(name);
	return true;
}

static bool get_object_class_key(const CVar* pBase, std::string& class_key)
{
	if (!pBase) return false;
	auto it = pBase->strut.find("__class");
	if (it == pBase->strut.end()) return false;
	if (!ISSTRINGG(it->second.type())) return false;
	class_key = lower_copy(it->second.str());
	return !class_key.empty();
}

static bool class_has_declared_member(const EngineRuntime* env, const CVar* pBase, const std::string& member_name)
{
	std::string class_key;
	if (!get_object_class_key(pBase, class_key))
		return true;
	if (!env)
		return false;
	auto cfd = env->classes.find(class_key);
	if (cfd == env->classes.end())
		return false;
	return cfd->second.defaults.find(member_name) != cfd->second.defaults.end();
}

static bool class_has_method(const EngineRuntime* env, const CVar* pBase, const std::string& method_name)
{
	std::string class_key;
	if (!get_object_class_key(pBase, class_key) || !env)
		return false;
	auto cfd = env->classes.find(class_key);
	if (cfd == env->classes.end())
		return false;
	return cfd->second.methods.find(lower_copy(method_name)) != cfd->second.methods.end();
}

static std::string preprocess_member_function_syntax(const std::string& src, std::set<int>& member_function_lines)
{
	std::string out = src;
	size_t pos = 0;
	int line = 1;
	while (pos < out.size())
	{
		size_t line_end = out.find('\n', pos);
		if (line_end == std::string::npos) line_end = out.size();
		// Rewrite only real code: never touch text inside a string literal or a comment.
		// The lexer escapes an embedded quote by doubling it (""), so a plain toggle tracks it.
		bool in_string = false;
		for (size_t i = pos; i < line_end; ++i)
		{
			if (out[i] == '"')
			{
				in_string = !in_string;
				continue;
			}
			if (in_string)
				continue;
			if (out[i] == '/' && i + 1 < line_end && out[i + 1] == '/')
				break; // rest of the line is a comment
			if (!starts_with_keyword(out, i, line_end, "member")) continue;
			size_t j = skip_spaces(out, i + 6, line_end);
			if (!starts_with_keyword(out, j, line_end, "function")) continue;
			for (size_t k = i; k < i + 6; ++k) out[k] = ' ';
			member_function_lines.insert(line);
			i = j + 7;
		}

		if (line_end < out.size())
		{
			++line;
			pos = line_end + 1;
		}
		else
			break;
	}
	return out;
}

static std::string preprocess_zero_arg_call_syntax(const std::string& src, std::set<std::pair<int, std::string>>& zero_arg_call_sites)
{
	std::string out = src;
	bool in_string = false;
	int line = 1;
	for (size_t i = 0; i < out.size(); ++i)
	{
		if (out[i] == '\n')
		{
			++line;
			continue;
		}
		if (out[i] == '"')
		{
			in_string = !in_string;
			continue;
		}
		if (in_string)
			continue;
		if (out[i] == '/' && i + 1 < out.size() && out[i + 1] == '/')
		{
			while (i < out.size() && out[i] != '\n') ++i;
			if (i < out.size())
			{
				++line;
			}
			continue;
		}
		if (!is_ident_char(out[i]) || std::isdigit((unsigned char)out[i]) || out[i] == '?')
			continue;

		const size_t name_begin = i;
		while (i < out.size() && is_ident_char(out[i])) ++i;
		const size_t name_end = i;
		std::string name = lower_copy(out.substr(name_begin, name_end - name_begin));
		size_t open = skip_spaces(out, name_end, out.size());
		if (open >= out.size() || out[open] != '(')
			continue;
		size_t close = skip_spaces(out, open + 1, out.size());
		if (close >= out.size() || out[close] != ')')
			continue;
		zero_arg_call_sites.insert({ line, name });
		for (size_t k = open; k <= close; ++k)
			out[k] = ' ';
		i = close;
	}
	return out;
}

static std::string preprocess_module_scope_syntax(const std::string& src)
{
	std::string out = src;
	bool in_string = false;
	for (size_t i = 0; i + 1 < out.size(); ++i)
	{
		if (out[i] == '"')
		{
			in_string = !in_string;
			continue;
		}
		if (in_string)
			continue;
		if (out[i] == '/' && out[i + 1] == '/')
		{
			while (i < out.size() && out[i] != '\n') ++i;
			continue;
		}
		if (out[i] == ':' && out[i + 1] == ':')
		{
			out[i] = '.';
			out.erase(i + 1, 1);
		}
	}
	return out;
}

static void mark_member_function_nodes(AstNode* p, const std::set<int>& member_function_lines)
{
	for (; p; p = p->next)
	{
		if (p->type == T_FUNCTION && member_function_lines.find(p->line) != member_function_lines.end())
			p->suppress = UDF_DECL_MEMBER;
		if (p->child) mark_member_function_nodes(p->child, member_function_lines);
		if (p->alt) mark_member_function_nodes(p->alt, member_function_lines);
	}
}

static void mark_explicit_zero_arg_call_nodes(AstNode* p, const std::set<std::pair<int, std::string>>& zero_arg_call_sites)
{
	for (; p; p = p->next)
	{
		if ((p->type == T_ID || p->type == N_STRUCT || p->type == N_CALL) && p->str &&
			zero_arg_call_sites.find({ p->line, lower_copy(p->str) }) != zero_arg_call_sites.end())
			p->suppress |= AST_FLAG_EXPLICIT_ZERO_ARG_CALL;
		if (p->child) mark_explicit_zero_arg_call_nodes(p->child, zero_arg_call_sites);
		if (p->alt) mark_explicit_zero_arg_call_nodes(p->alt, zero_arg_call_sites);
	}
}

static bool parse_class_source(
	const std::string& src,
	std::string& class_name_lower,
	std::vector<std::pair<std::string, std::string>>& members,
	std::vector<std::pair<std::string, std::string>>& methods,
	std::string& emsg)
{
	std::vector<std::string> lines;
	{
		std::stringstream ss(src);
		std::string line;
		while (std::getline(ss, line))
			lines.push_back(line);
	}
	if (lines.empty()) {
		emsg = "Class file is empty.";
		return false;
	}
	int class_header = -1;
	for (int i = 0; i < (int)lines.size(); ++i)
	{
		if (!is_blank_or_comment_line(lines[i])) { class_header = i; break; }
	}
	if (class_header < 0) {
		emsg = "Class file has no class definition.";
		return false;
	}
	{
		auto t = lines[class_header];
		trim(t, string(" \t\r"));
		if (!starts_with_keyword(t, 0, t.size(), "class")) {
			emsg = "Class file must start with \"class <Name>\".";
			return false;
		}
		auto i = skip_spaces(t, 5, t.size());
		auto name = t.substr(i);
		trim(name, string(" \t\r"));
		if (name.empty()) {
			emsg = "Class name missing after \"class\".";
			return false;
		}
		class_name_lower = lower_copy(name);
	}
	for (int i = class_header + 1; i < (int)lines.size(); )
	{
		auto t = lines[i];
		trim(t, string(" \t\r"));
		if (t.empty() || t.rfind("//", 0) == 0) { ++i; continue; }
		if (is_end_line(t))
		{
			for (int j = i + 1; j < (int)lines.size(); ++j)
			{
				if (!is_blank_or_comment_line(lines[j]))
				{
					emsg = "Unexpected class item after class end: " + strip_line_comment(lines[j]);
					return false;
				}
			}
			break;
		}
		if (line_starts_with_member_function(t))
		{
			emsg = "Class methods must use \"method\", not \"member function\".";
			return false;
		}
		std::string mname, mexpr;
		if (parse_member_declaration(t, mname, mexpr))
		{
			if (is_reserved_class_member_name(mname)) {
				emsg = "Reserved class member name: " + mname;
				return false;
			}
			members.push_back({ mname, mexpr });
			++i;
			continue;
		}
		if (starts_with_keyword(t, 0, t.size(), "method"))
		{
			std::string header_rest = t.substr(skip_spaces(t, 6, t.size()));
			std::string method_name_lower;
			if (!extract_method_name_from_header(header_rest, method_name_lower)) {
				emsg = "Cannot parse method header: " + t;
				return false;
			}
			std::ostringstream method_src;
			method_src << "member function " << header_rest << "\n";
			int depth = 0;
			bool consumed_legacy_end = false;
			int j = i + 1;
			for (; j < (int)lines.size(); ++j)
			{
				auto u = lines[j];
				trim(u, string(" \t\r"));
				if (is_blank_or_comment_line(u)) continue;
				if (depth == 0 && starts_with_keyword(u, 0, u.size(), "method"))
					break;
				if (depth == 0 && is_end_line(u)) {
					consumed_legacy_end = true;
					break;
				}
				if (is_end_line(u))
					--depth;
				method_src << lines[j] << "\n";
				if (!is_end_line(u) && is_block_begin_line(u))
					++depth;
			}
			if (depth != 0) {
				emsg = "Method \"" + method_name_lower + "\" has unmatched end.";
				return false;
			}
			methods.push_back({ method_name_lower, method_src.str() });
			i = consumed_legacy_end ? j + 1 : j;
			continue;
		}
		emsg = "Unknown top-level class item: " + t;
		return false;
	}
	return true;
}

//Application-wide global variables
//vector<auxContext*> xscope;

map<string, vector<CVar*>> glovar_dummy; // need some kind of global definition
map<string, vector<CVar*>> EngineRuntime::glovar = glovar_dummy;

AuxScope::AuxScope(string instr)
{
	node = NULL;
	done = false;
	script = instr;
	nodeAllocated = false;
	fBreak = false;
	fContinue = false;
	fExit = false;
}

AuxScope::~AuxScope()
{
	// 11/21/2022
	// Todo--necessary to clean up the node to avoid memory leak, but
	// running yydeleteAstNode(node, 0) as is will delete u.t_func->child->next
	// which is the udf function node without reseting to null
	// and you won't be able to call the udf again...
//	yydeleteAstNode(node, 0);
}

EngineRuntime::EngineRuntime(const int fs)
	: Fs(fs), curLine(-1), inTryCatch(0)
{
	version = AUXCORE_VERSION;
	shutdown = false;
	if (fs < 0)	throw "Internal error: Fs must be greater than 1.";
	xff[N_BLOCK] = &EngineRuntime::BLOCK;
	xff[T_FOR] = &EngineRuntime::FOR;
	xff[T_IF] = &EngineRuntime::IF;
	xff[T_WHILE] = &EngineRuntime::WHILE;
	xff[T_SWITCH] = &EngineRuntime::SWITCH;
	xff[T_TRY] = &EngineRuntime::TRY;
	xff[T_CATCH] = &EngineRuntime::CATCH;
	xff[T_CATCHBACK] = &EngineRuntime::CATCH;
	xff[N_HOOK] = &EngineRuntime::ID;
	xff[T_ID] = &EngineRuntime::ID;
	xff[N_CALL] = &EngineRuntime::ID;
	xff[N_TSEQ] = &EngineRuntime::TSEQ;
	xff[T_NUMBER] = &EngineRuntime::NUMBER;
	xff[T_STRING] = &EngineRuntime::STRING;
	xff[N_MATRIX] = &EngineRuntime::MATRIX;
	xff[N_VECTOR] = &EngineRuntime::VECTOR;
	xff[T_REPLICA] = &EngineRuntime::REPLICA;
	xff[T_ENDPOINT] = &EngineRuntime::ENDPOINT;
	xff['+'] = &EngineRuntime::ARITH_PLUS;
	xff['-'] = &EngineRuntime::ARITH_MINUS;
	xff['*'] = &EngineRuntime::ARITH_MULT;
	xff['/'] = &EngineRuntime::ARITH_DIV;
	xff[T_MATRIXMULT] = &EngineRuntime::MATRIXMULT; // "**"
	xff['%'] = &EngineRuntime::ARITH_MOD;
	xff[T_TRANSPOSE] = &EngineRuntime::TRANSPOSE;
	xff[T_NEGATIVE] = &EngineRuntime::NEGATIVE;
	xff[T_OP_SHIFT] = &EngineRuntime::TIMESHIFT;
	xff[T_OP_CONCAT] = &EngineRuntime::CONCAT;
	xff['<'] = &EngineRuntime::LOGIC;
	xff['>'] = &EngineRuntime::LOGIC;
	xff[T_LOGIC_OR] = &EngineRuntime::LOGIC;
	xff[T_LOGIC_AND] = &EngineRuntime::LOGIC;
	xff[T_LOGIC_LE] = &EngineRuntime::LOGIC;
	xff[T_LOGIC_GE] = &EngineRuntime::LOGIC;
	xff[T_LOGIC_EQ] = &EngineRuntime::LOGIC;
	xff[T_LOGIC_NE] = &EngineRuntime::LOGIC;
	xff[T_LOGIC_NOT] = &EngineRuntime::LOGIC;
	xff['@'] = &EngineRuntime::LEVELAT;
	xff[N_INITCELL] = &EngineRuntime::INITCELL;
	xff[T_BREAK] = &EngineRuntime::BREAK;
	xff[T_CONTINUE] = &EngineRuntime::CONTINUE;
	xff[T_RETURN] = &EngineRuntime::RETURN;

	type_arith_op.push_back('+');
	type_arith_op.push_back('-');
	type_arith_op.push_back('*');
	type_arith_op.push_back('/');
	type_arith_op.push_back('^');
	type_arith_op.push_back('@');
	type_arith_op.push_back('%');
	type_arith_op.push_back(T_POSITIVE);
	type_arith_op.push_back(T_NEGATIVE);
	type_arith_op.push_back(T_TRANSPOSE);
	type_arith_op.push_back(T_MATRIXMULT);
	type_arith_op.push_back(T_OP_SHIFT);
	type_arith_op.push_back(T_OP_CONCAT);
	type_condition.push_back('>');
	type_condition.push_back('<');
	type_condition.push_back(T_LOGIC_EQ);
	type_condition.push_back(T_LOGIC_NE);
	type_condition.push_back(T_LOGIC_LE);
	type_condition.push_back(T_LOGIC_GE);
	type_condition.push_back(T_LOGIC_NOT);
	type_condition.push_back(T_LOGIC_AND);
	type_condition.push_back(T_LOGIC_OR);
	type_blockflow.push_back(T_IF);
	type_blockflow.push_back(T_FOR);
	type_blockflow.push_back(T_WHILE);
	type_blockflow.push_back(T_SWITCH);
	type_blockflow.push_back(T_TRY);
	type_blockflow.push_back(T_CATCH);
	type_blockflow.push_back(T_CATCHBACK);
	type_blockflow.push_back(N_BLOCK);
}

EngineRuntime::~EngineRuntime()
{
	auxe_close_native_modules(*this);
}

OpenFiles::~OpenFiles()
{
	for (auto& entry : entries) {
		if (entry.second.open) fclose(entry.second.fp);
	}
}

void AuxScope::outputbinding_for_eval_lhs(const AstNode* plhs)
{
	assert(plhs->type == N_VECTOR);
	AstNode* p = ((AstNode*)plhs->str)->alt;
	if (SigExt.empty())
	{ // For built-in functions with multiple return values (e.g., max or min)
		// at this point, SigExt should be prepared
		// empty means this is a function returning a single or no argument
		if (p->next)
			throw exception_etc(*this, p, "Too many output arguments.").raise();
	}
	else
	{
		// add something if you want to impose any other conditions example not allowing [5,x] = func(x) or [a(id),b] = func(x,y)
		for (; p; p = p->next) {
			if (p->type==T_NUMBER)
				throw exception_etc(*this, p, "No Number on LHS.").raise();
		}
	}
}

void AuxScope::outputbinding(const AstNode* plhs)
{
	if (SigExt.empty())
	{
		AstNode* p = ((AstNode*)plhs->str)->alt;
		if (p->next)
			throw exception_etc(*this, p, "Too many output arguments.").raise();
		bind_psig(p, &Sig);
	}
	else
	{
		vector<unique_ptr<CVar>>::iterator it = SigExt.begin();
		for (AstNode* p = ((AstNode*)plhs->str)->alt; p; p = p->next)
		{
			bind_psig(p, it->get());
			it++;
			if (it == SigExt.end() && p->next)
			{
				SigExt.clear(); // without this, a subsequent call to this function has invalid elements of SigExt *it->release() will crash.
				throw exception_etc(*this, p, "Too many output arguments.").raise();
			}
		}
	}
}

void AuxScope::outputbinding(const AstNode *pnode, size_t nArgout)
{
	auto count = 0;
	assert(lhs);
	// lhs must be T_ID, N_VECTOR, or N_ARGS
	AstNode *pp = lhs;
	if (lhs->type == N_VECTOR)
		pp = ((AstNode *)lhs->str)->alt;
	for (auto varname : son->u.argout)
	{
		if (son->Vars.find(varname) != son->Vars.end())
		{
			bind_psig(pp, &son->Vars[varname]);
			if (count++ == 0)
			{
				Sig = son->Vars[varname]; //why is this needed? -- so update go Sig with non-go Sig 2/9/2019
				pgo = NULL;
			}
		}
		else if (son->GOvars.find(varname) != son->GOvars.end())
		{
			//if (son->GOvars[varname].size() > 1) // need to make an CSIG_HDLARRAY object
			//	pgo = MakeGOContainer(son->GOvars[varname]);
			//else
//				pgo = son->GOvars[varname].front();
//			if (count++ == 0)
//				Sig = *pgo; //Ghost output to console
//			SetVar(pp->str, pgo);
		}
		if (count == nArgout) break;
		pp = pp->next;
		if (!pp) break;
	}
	lhs = nullptr;
}
inline void AuxScope::throw_LHS_lvalue(const AstNode* pn, bool udf)
{
	ostringstream out;
	out << "LHS must be an l-value. ";
	if (udf)
	{
		out << "Name conflict between the LHS variable " << endl;
		out << "\"" << pn->str << "\" and a user-defined function" << endl;
//		out << pEnv->udf[pn->str].fullname;
	}
	else if (pn->type == N_MATRIX)
	{
		out << " (cannot have a matrix on the LHS). ";
	}
	else if (pn->type == N_VECTOR)
	{
		out << " (LHS can be a vector [...] only if RHS is a function call.) ";
	}
	else
	{
		out << pn->str << " is a built-in function.";
	}
	throw exception_misuse(*this, pn, out.str()).raise();
}

AstNode* AuxScope::makenodes(const string& instr)
{
	int res;
	char* errmsg;
	if (instr.empty()) return node;
	std::set<int> member_function_lines;
	std::set<std::pair<int, std::string>> zero_arg_call_sites;
	std::string parser_input = preprocess_member_function_syntax(instr, member_function_lines);
	parser_input = preprocess_zero_arg_call_syntax(parser_input, zero_arg_call_sites);
	parser_input = preprocess_module_scope_syntax(parser_input);
	if (nodeAllocated) {
		yydeleteAstNode(node, 0);
		nodeAllocated = false;
	}
	AstNode* out = NULL;
	// Flex and Bison share scanner, location and error state across scopes.
	static std::mutex parserMutex;
	std::lock_guard<std::mutex> parserLock(parserMutex);
	reset_stack_ptr();
	if ((res = yysetNewStringToScan(parser_input.c_str(), NULL /*str_autocorrect*/)))
	{
		throw "[INTERNAL ERROR] yysetNewStringToScan() failed!";
	}
	res = yyparse(&out, &errmsg);
	if (out && !member_function_lines.empty())
		mark_member_function_nodes(out, member_function_lines);
	if (out && !zero_arg_call_sites.empty())
		mark_explicit_zero_arg_call_nodes(out, zero_arg_call_sites);
	nodeAllocated = out ? true : false;
	if (!errmsg && res == 2)
	{
		throw "[INTERNAL ERROR] Out of memory!";
	}
	if (errmsg) {
		if (nodeAllocated) {
			yydeleteAstNode(out, 0);
			nodeAllocated = false;
			out = NULL;
		}
		emsg = errmsg;
		return NULL;
	}
	script = instr;
	return out;
}

vector<CVar*> AuxScope::Compute()
{
	// There are many reasons to use this function as a Gateway function in the application, avoiding calling Compute(xtree) directly.
	// Call Compute(xtree) only if you know exactly what's going on. 11/8/2017 bjk
	vector<CVar*> res;
	Sig.cell.clear();
	Sig.strut.clear();
	Sig.progressive.reset();
	Sig.struts.clear();
	SigExt.clear();
	Sig.functionEvalRes = false;
	lhs = NULL;
	if (!node) {
		res.push_back(&Sig);
		return res;
	}
	fBreak = false;
	fContinue = false;
	if (node->type == N_BLOCK) {
		AstNode* p = node->next;
		while (p)
		{
			res.push_back(process_statement(p));
			p = p->next;
			lhs = NULL; // to clear lhs from the last statement in the block 7/23/2019
		}
	}
	else
	{
		CVar* r;
		baselevel.push_back(level);
		r = process_statement(node);
		res.push_back(r);
		baselevel.pop_back();
	}
	return res;
}

CVar* AuxScope::Compute(const AstNode* pnode)
{
	//Need to clear these to avoid lingering effects. Necessary for input arguments binding in PrepareAndCallUDF
	Sig.cell.clear();
	Sig.strut.clear();
	Sig.progressive.reset();
	Sig.struts.clear();
	Sig.functionEvalRes = false;
	if (pEnv->xff.find(pnode->type)== pEnv->xff.end())
	{
		ostringstream oss;
		oss << "Unknown node type, TYPE=" << pnode->type;
		throw exception_etc(*this, pnode, oss.str()).raise();
	}
	// Leaving these lines for future references--
	// EngineRuntime::xflow_func fp = pEnv->xff[pnode->type];
	// return (pEnv->*fp)(this, pnode);
	return (pEnv->*pEnv->xff[pnode->type])(this, pnode);
}

CVar* AuxScope::TSeq(const AstNode* pnode, AstNode* p)
{
	//For now (6/12/2018) only [vector1][vector2] where two vectors have the same length.
	if (p && p->type == N_VECTOR && p->str)
	{
		AstNode* item = ((AstNode*)p->str)->alt;
		int unitMask = 0;
		int hasBare = 0;
		for (AstNode* q = item; q; q = q->next)
		{
			if (q->type == T_NUMBER)
			{
				if (q->suppress)
					unitMask |= q->suppress;
				else
					hasBare = 1;
			}
		}
		if (hasBare && unitMask)
		{
			if (count_time_unit_bits(unitMask) != 1)
				throw exception_etc(*this, pnode, "Skipped time unit is invalid when mixed units are used.").raise();
			double scale = unit_mask_to_ms_scale(unitMask);
			for (AstNode* q = item; q; q = q->next)
				if (q->type == T_NUMBER && q->suppress == 0)
					q->dval *= scale;
		}
		for (AstNode* q = item; q; q = q->next)
			if (q->type == T_NUMBER)
				q->suppress = 0;
	}
	CVar tsig2, tsig = Compute(p);
	auto type1 = tsig.type();
	if (type1 > 2)
	{
		strcpy(pnode->str, "TSEQ"); // what is this? 12/24/2021
		throw exception_etc(*this, pnode, "Invalid tmark array").raise();
	}
	if (pnode->child->next) {
		//[tvalues][val] pnode->child->next is N_VECTOR for val
		//[tvalues][val;] pnode->child->next is N_MATRIX for val
		tsig2 = Compute(pnode->child->next);
		ensureVector3(*this, pnode, tsig2, "vector expected for tseq");
		if (tsig2.nGroups == 1)
		{
			//if
			if (pnode->child->next->type == N_VECTOR)
			{
				if (tsig2.nSamples != tsig.nSamples)
				{
					strcpy(pnode->str, "TSEQ");
					throw exception_etc(*this, pnode, "Time-point and value arrays must have the same length.").raise();
				}
			}
			else //pnode->child->next->type == N_MATRIX
			{
				//ok
			}
		}
		else
		{
			if (tsig2.nGroups != tsig.nSamples)
			{
				strcpy(pnode->str, "TSEQ");
				throw exception_etc(*this, pnode, "Time-point and value arrays must have the same length.").raise();
			}
		}
	}
	Sig.Reset(tsig.GetFs());
	CTimeSeries tp, * run(&Sig);
	if (pnode->str && pnode->str[0] == 'R') //Relative tmarks
	{
		tp.SetFs(0); // new fs is 0.
		Sig.SetFs(0);
	}
	else // if it is not relative, fs is set from the current system default.
		tp.SetFs(GetFs());
	for (unsigned int k = 0; k < tsig.nSamples; k++)
	{
		tp.tmark = tsig.buf[k];
		if (tsig2.nSamples > 0)
		{
			if (tsig2.nGroups == 1 && pnode->child->next->type == N_VECTOR)
				tp.SetValue(tsig2.buf[k]);
			else
			{
				unsigned int len = tsig2.Len();
				tp.UpdateBuffer(len);
				memcpy(tp.buf, tsig2.buf + len * k, len * sizeof(auxtype));
			}
		}
		if (k == 0) *run = tp;
		else
		{
			run->chain = new CTimeSeries;
			run = run->chain;
			*run = tp;
		}
	}
	Sig.setsnap(0); // why is it necessary? 1/6/2022
	return &Sig;
}

static AstNode* get_next_parsible_node(AstNode* pn)
{
	return pn->alt;
}

// The record builtin consumes the callback name. Do not dispatch it again as
// a method on the newly returned recording handle.
static AstNode* record_callback_suffix(AstNode* pn)
{
	if (!pn->str || strcmp(pn->str, "record") != 0) return nullptr;
	if (pn->type == T_ID && pn->alt && pn->alt->type == N_ARGS)
		pn = pn->alt;
	else if (pn->type != N_STRUCT)
		return nullptr;
	return pn->alt && pn->alt->type == N_STRUCT ? pn->alt : nullptr;
}

static bool is_channel_selector_suffix(const AstNode* pn)
{
	if (!pn || pn->type != N_STRUCT || !pn->str)
		return false;
	return !strcmp(pn->str, "left") || !strcmp(pn->str, "right");
}

struct ChannelSelectorAltGuard
{
	AstNode* node;
	AstNode* savedAlt;

	ChannelSelectorAltGuard(AstNode* n, AstNode* alt)
		: node(n), savedAlt(alt)
	{
		if (node) node->alt = nullptr;
	}

	~ChannelSelectorAltGuard()
	{
		if (node) node->alt = savedAlt;
	}
};

bool AuxScope::IsConditional(const AstNode* pnode)
{
	if (!pnode) return false;
	switch (pnode->type) {
	case '<':
	case '>':
	case T_LOGIC_EQ:
	case T_LOGIC_NE:
	case T_LOGIC_LE:
	case T_LOGIC_GE:
	case T_LOGIC_NOT:
	case T_LOGIC_AND:
	case T_LOGIC_OR:
		return true;
	default:
		return false;
	}
}

string AuxScope::ComputeString(const AstNode* p)
{
	return (p->type == T_STRING) ? p->str : Compute(p)->str();
}

AstNode* AuxScope::searchtree(const AstNode* pTarget, AstNode* pStart)
{ // search pTarget in all lower nodes (child, alt, next) in pStart
	// return NULL if not found
	if (pStart->line != pTarget->line) return NULL;
	AstNode* p = pStart;
	while (p)
	{
		if (p == pTarget)  return u.pLastRead = p;
		if (p->alt) if (searchtree(pTarget, p->alt)) { u.pLastRead = pStart;  return p->alt; }
		if (p->child) if (searchtree(pTarget, p->child)) { u.pLastRead = pStart;  return p->child; }
		if (p->next) if (searchtree(pTarget, p->next)) { u.pLastRead = pStart;  return p->next; }
		return NULL;
	}
	return NULL;
}
const AstNode* AuxScope::searchtree(const AstNode* p, int type, int line2check)
{ // if there's a node with "type" in the tree, return that node
	// if line2check is specified (positive), that means search is good only for the same line, if it reaches the next line, it returns NULL
	// line2check was added to check replica on the RHS (to stop the search if it moves on to the next line), but it's a faulty approach because multiple statements can be on the same line
	// The issue was resolved to limit search to the case when LHS exists (assignment, not singular expression) regardless of line
	// so for now line2check is not needed any more, but keep this for the future 10/16/2022
	if (!p)
		return NULL;
	if (line2check > 0 && line2check != p->line)
		return NULL;
	if (p->type == N_VECTOR || p->type == N_MATRIX) // for [  ], search must continue through p->str
		return searchtree(((AstNode*)p->str)->alt, type, line2check);
	if (p->type == type) return p;
	if (p->child)
	{
		if (p->child->type == type) return p->child;
		else
		{
			if (searchtree(p->child, type, line2check)) return p->child;
			if (searchtree(p->alt, type, line2check)) return p->alt;
		}
	}
	if (p->alt)
	{
		if (p->alt->type == type) return p->alt;
		else
		{
			if (searchtree(p->alt, type, line2check)) return p->alt;
			if (searchtree(p->child, type, line2check)) return p->child;
		}
	}
	if (p->next)
	{
		if (p->next->type == type) return p->next;
		else return searchtree(p->next, type, line2check);
	}
	return NULL;
}

static bool ensure_class_loaded(AuxScope& ths, const std::string& class_name_lower, std::string& emsg)
{
	auto found = ths.pEnv->classes.find(class_name_lower);
	if (found != ths.pEnv->classes.end() && found->second.loaded)
		return true;

	std::string fullpath;
	FILE* clsfile = ths.fopen_from_path(class_name_lower, "aux", fullpath);
	if (!clsfile)
		return false;

	std::string filecontent;
	if (GetFileText(clsfile, filecontent) <= 0)
	{
		fclose(clsfile);
		emsg = "Cannot read class file: " + class_name_lower;
		return false;
	}
	fclose(clsfile);
	std::transform(fullpath.begin(), fullpath.end(), fullpath.begin(), ::tolower);
	{
		std::stringstream ss(filecontent);
		std::string first;
		while (std::getline(ss, first))
		{
			if (is_blank_or_comment_line(first))
				continue;
			trim(first, string(" \t\r"));
			if (!starts_with_keyword(first, 0, first.size(), "class"))
				return false; // this is a regular UDF file, not a class file
			break;
		}
	}

	std::string parsed_name;
	std::vector<std::pair<std::string, std::string>> members;
	std::vector<std::pair<std::string, std::string>> methods;
	if (!parse_class_source(filecontent, parsed_name, members, methods, emsg))
		return false;
	if (parsed_name != class_name_lower)
	{
		emsg = "Class name mismatch: expected \"" + class_name_lower + "\", found \"" + parsed_name + "\".";
		return false;
	}

	AuxClassDef cls;
	cls.name = parsed_name;
	cls.fullname = fullpath;
	cls.content = filecontent;

	for (const auto& m : members)
	{
		CVar defval;
		if (!m.second.empty())
		{
			AuxScope evalscope(ths.pEnv);
			std::string evalscript = "__class_member_tmp__=" + m.second;
			AstNode* evalnode = evalscope.makenodes(evalscript);
			if (!evalnode)
			{
				emsg = "Invalid default for member \"" + m.first + "\" in class \"" + class_name_lower + "\".";
				return false;
			}
			evalscope.node = evalnode;
			evalscope.Compute();
			auto it = evalscope.Vars.find("__class_member_tmp__");
			if (it == evalscope.Vars.end())
			{
				emsg = "Failed evaluating default for member \"" + m.first + "\" in class \"" + class_name_lower + "\".";
				return false;
			}
			defval = it->second;
		}
		cls.defaults[m.first] = defval;
	}

	for (const auto& m : methods)
	{
		AuxScope methodscope(ths.pEnv);
		AstNode* methodtree = methodscope.makenodes(m.second);
		if (!methodtree)
		{
			emsg = "Invalid method \"" + m.first + "\" in class \"" + class_name_lower + "\".";
			return false;
		}
		AstNode* fn = (methodtree->type == N_BLOCK) ? methodtree->next : methodtree;
		if (!fn || fn->type != T_FUNCTION)
		{
			emsg = "Method \"" + m.first + "\" did not parse to a function node.";
			return false;
		}
		// A formal parameter that shares a member name would shadow that member for the whole
		// call, leaving it unreachable from the body. Reject the collision here rather than
		// letting the ambiguity surface as a silently dropped or silently overwritten member.
		for (AstNode* pf = fn->child ? fn->child->child : nullptr; pf; pf = pf->next)
		{
			if (!pf->str) continue;
			if (cls.defaults.find(pf->str) != cls.defaults.end())
			{
				emsg = "Method \"" + m.first + "\" parameter \"" + pf->str +
					"\" collides with member \"" + pf->str + "\" in class \"" + class_name_lower +
					"\". Rename the parameter.";
				return false;
			}
		}
		std::string udf_key = "__class__" + class_name_lower + "__" + m.first;
		if (fn->str) free(fn->str);
		fn->str = (char*)calloc(udf_key.size() + 1, 1);
		strcpy(fn->str, udf_key.c_str());
		UDF ud;
		ud.uxtree = fn;
		ud.fullname = fullpath;
		ud.content = m.second;
		ths.pEnv->udf[udf_key] = ud;
		cls.methods[m.first] = udf_key;
	}

	cls.loaded = true;
	ths.pEnv->classes[class_name_lower] = cls;
	return true;
}

static bool try_instantiate_class_call(AuxScope& ths, const AstNode* pCalling, CVar& out, std::string& emsg)
{
	if (!pCalling || !pCalling->str)
		return false;
	if (pCalling->type != T_ID && pCalling->type != N_CALL)
		return false;
	if (pCalling->type == T_ID &&
		!(pCalling->alt && pCalling->alt->type == N_ARGS) &&
		!(pCalling->suppress & AST_FLAG_EXPLICIT_ZERO_ARG_CALL))
		return false;
	std::string class_key = lower_copy(pCalling->str);
	if (!ensure_class_loaded(ths, class_key, emsg))
		return false;

	auto it = ths.pEnv->classes.find(class_key);
	if (it == ths.pEnv->classes.end() || !it->second.loaded)
		return false;

	out.Reset();
	out.strut.clear();
	out.struts.clear();
	for (const auto& kv : it->second.defaults)
		out.strut[kv.first] = kv.second;
	CVar class_name_holder;
	class_name_holder.SetString(class_key.c_str());
	out.strut["__class"] = class_name_holder;

	std::string ctor_name = class_key;
	if (it->second.methods.find(ctor_name) == it->second.methods.end())
		ctor_name = "init";
	if (it->second.methods.find(ctor_name) != it->second.methods.end())
	{
		AstNode fake = *pCalling;
		fake.type = N_STRUCT;
		fake.str = (char*)ctor_name.c_str();
		ths.PrepareAndCallUDF(&fake, &out);
	}
	return true;
}

static bool has_explicit_call_args(const AstNode* pnode)
{
	if (!pnode)
		return false;
	return pnode->type == N_CALL ||
		(pnode->suppress & AST_FLAG_EXPLICIT_ZERO_ARG_CALL) ||
		(pnode->alt && pnode->alt->type == N_ARGS);
}

static bool try_call_native_module_function(AuxScope& ths, AstNode* ptree, CVar** psigBase, AstNode** pnext)
{
	if (!ptree || !ptree->str)
		return false;
	string qualified_name;
	AstNode* func_node = nullptr;
	bool member_qualified_call = false;

	if (ptree->type == T_ID && ptree->alt && ptree->alt->type == N_STRUCT) {
		func_node = ptree->alt;
		if (!func_node->str)
			return false;
		if (!ths.pEnv || !ths.pEnv->ResolveNativeModuleFunction(ptree->str, func_node->str, qualified_name))
			return false;
		if (ptree->child)
			ths.throw_LHS_lvalue(ptree, false);
	} else if (ptree->type == N_STRUCT && *psigBase) {
		if (!ptree->alt || ptree->alt->type != N_STRUCT || !ptree->alt->str)
			return false;
		func_node = ptree->alt;
		if (!ths.pEnv || !ths.pEnv->ResolveNativeModuleFunction(ptree->str, func_node->str, qualified_name))
			return false;
		member_qualified_call = true;
	}

	if (!func_node)
		return false;
	if (func_node->alt && func_node->alt->type != N_ARGS)
		throw exception_etc(ths, func_node, qualified_name + " has an invalid native module call suffix.").raise();

	vector<CVar> args;
	const AstNode* arg = func_node->alt ? func_node->alt->child : nullptr;
	bool has_receiver = member_qualified_call;
	if (member_qualified_call) {
		ths.Sig = **psigBase;
		for (; arg; arg = arg->next) {
			AuxScope smallAuxScope(&ths);
			smallAuxScope.Compute(arg);
			args.push_back(smallAuxScope.Sig);
		}
	} else if (arg) {
		ths.Compute(arg);
		has_receiver = true;
		for (arg = arg->next; arg; arg = arg->next) {
			AuxScope smallAuxScope(&ths);
			smallAuxScope.Compute(arg);
			args.push_back(smallAuxScope.Sig);
		}
	} else {
		ths.Sig.Reset();
	}

	CVar out;
	string err;
	if (ths.pEnv->InvokeNativeModuleFunction(qualified_name, &ths, has_receiver, member_qualified_call, args, out, err) != 0) {
		if (err.empty())
			err = qualified_name + "(): native module callback failed.";
		throw exception_etc(ths, func_node, err).raise();
	}
	ths.Sig = out;
	*psigBase = &ths.Sig;
	*pnext = func_node->alt ? get_next_parsible_node(func_node->alt) : get_next_parsible_node(func_node);
	return true;
}

AstNode* AuxScope::read_node(CVar** psigBase, AstNode* ptree)
{
	if (ptree->type == T_OP_CONCAT || ptree->type == '+' || ptree->type == '-' || ptree->type == T_TRANSPOSE || ptree->type == T_MATRIXMULT
		|| ptree->type == '*' || ptree->type == '/' || ptree->type == T_OP_SHIFT || ptree->type == T_NEGATIVE || IsConditional(ptree))
	{ //No further actions
		return get_next_parsible_node(ptree);
	}
	string emsg;
	AstNode* p = ptree;
	int ind(0);
	CVar* pres;
	ostringstream out;
	AstNode* module_next = nullptr;
	if (try_call_native_module_function(*this, ptree, psigBase, &module_next))
		return module_next;
	if ((ptree->type == T_ID || ptree->type == N_CALL || ptree->type == N_STRUCT) && pEnv->IsValidBuiltin(ptree->str))
	{
		if (ptree->type == T_ID && !has_explicit_call_args(ptree))
			throw exception_etc(*this, ptree, string(ptree->str) + "() requires parentheses for a zero-argument function call.").raise();
		AstNode* channelSelectorIndex = nullptr;
		if (is_channel_selector_suffix(ptree) && ptree->alt &&
			(ptree->alt->type == N_ARGS || ptree->alt->type == N_TIME_EXTRACT || ptree->alt->type == N_CELL))
		{
			channelSelectorIndex = ptree->alt;
			ChannelSelectorAltGuard guard(ptree, channelSelectorIndex);
			HandleAuxFunction(ptree);
		}
		else
			HandleAuxFunction(ptree);
		// In a top-level assignment e.g., a = 1; ptree->child should be checked instead
		if (ptree->child)	throw_LHS_lvalue(ptree, false);
		*psigBase = &Sig;
		// if a function call follows N_ARGS, skip it for next_parsible_node
		if (!channelSelectorIndex && ptree->alt)
		{
			if (auto* callback = record_callback_suffix(ptree))
				ptree = callback;
			else if (ptree->alt->type == N_ARGS || ptree->alt->type == N_HOOK)
				ptree = ptree->alt; // to skip N_ARGS
		}
	}
	else if (ptree->type == N_ARGS)
	{
		CVar base = **psigBase;
		CVar ind;
		CVar logicalSelector;
		bool firstIndexWasLogical = false;
		eval_index(ptree->child, base, ind, &firstIndexWasLogical, &logicalSelector);
		const bool singleIndex = ptree->child && !ptree->child->next;
		if (firstIndexWasLogical && singleIndex && ISAUDIO(base.type()) &&
			extract_audio_by_logical_condition(Sig, logicalSelector, base))
		{
			// Logical audio indexing keeps each contiguous true run at its original time.
		}
		else if (ind.nSamples == 0)
			Sig.Reset();
		else
		{
			// A single logical mask addresses the serialized contents of a grouped value.
			// Reading through that mask therefore returns a vector; indexed writes still use
			// the original grouped LHS and retain its shape.
			if (firstIndexWasLogical && singleIndex && base.nGroups > 1)
				ind.nGroups = 1;
			extract_by_index(Sig, ind, base, false);
		}
		*psigBase = &Sig;
	}
	else if (ptree->type == N_TIME_EXTRACT)
	{
		CVar base = **psigBase;
		if (!ISAUDIO(base.type())) {
			out << "LHS must be audio.";
			throw exception_etc(*this, ptree, out.str()).raise();
		}
		CSignals timepoints = gettimepoints(&base, ptree);
		if (base.next)
			timepoints.SetNextChan(gettimepoints(base.next, ptree));
		Sig = base;
		Sig.Crop(timepoints);
		*psigBase = &Sig;
	}
	else if (ptree->type == N_CELL)
	{
		if (!*psigBase)
			throw exception_etc(*this, ptree, "Brace selection requires a receiver.").raise();
		AuxScope selectorScope(this);
		CVar selector = *selectorScope.Compute(ptree->child);
		if (!ISSCALARG(selector.type()) || !std::isfinite(selector.value()) ||
			selector.value() < 1. || std::floor(selector.value()) != selector.value() ||
			selector.value() >= std::ldexp(1., std::numeric_limits<uint64_t>::digits))
			throw exception_etc(*this, ptree, "Brace index must be a positive integer scalar.").raise();

		CVar* receiver = *psigBase;
		const uint64_t ordinal = (uint64_t)selector.value();
		if (!receiver->cell.empty())
		{
			if (ordinal > receiver->cell.size())
			{
				out << "Cell index " << ordinal;
				throw exception_range(*this, ptree, out.str(), "").raise();
			}
			*psigBase = &receiver->cell[(size_t)ordinal - 1];
			Sig = **psigBase;
		}
		else
		{
			Sig = temporal_block_by_ordinal(*receiver, ordinal, ptree);
			*psigBase = &Sig;
		}
	}
	else if (ptree->type == T_REPLICA || ptree->type == T_ENDPOINT)
	{
		Sig = **psigBase;
	}
	else if (ptree->type == N_HOOK)
	{
		pres = GetGlobalVariable(ptree, ptree->str);
		if (!pres)
			throw exception_etc(*this, ptree, string("Undefined special variable: ") + ptree->str).raise();
		*psigBase = pres;
	}
	else
	{
		//Need to scan the whole statement whether this is a pgo statement requiring an update of GO
		if (!(pres = GetVariable(ptree->str, ptree, *psigBase)))
		{
			CVar ctor_obj;
			string class_err;
			if (try_instantiate_class_call(*this, ptree, ctor_obj, class_err))
			{
				Sig = ctor_obj;
				*psigBase = &Sig;
				if (ptree->alt && (ptree->alt->type == N_ARGS || IsConditional(ptree->alt)))
					ptree = ptree->alt;
				return get_next_parsible_node(ptree);
			}
			if (!class_err.empty())
				throw exception_etc(*this, ptree, class_err.c_str()).raise();
			if (ptree->type == N_STRUCT && *psigBase && class_has_method(pEnv, *psigBase, ptree->str))
			{
				if (ptree->child)	throw_LHS_lvalue(ptree, true);
				PrepareAndCallUDF(ptree, *psigBase);
				*psigBase = &Sig;
				if (ptree->alt && (ptree->alt->type == N_ARGS || IsConditional(ptree->alt)))
					ptree = ptree->alt;
				return get_next_parsible_node(ptree);
			}
			AstNode* t_func;
			if ((t_func = ReadUDF(emsg, string(ptree->str))))
			{
				if (ptree->type == T_ID && !has_explicit_call_args(ptree))
					throw exception_etc(*this, ptree, string(ptree->str) + "() requires parentheses for a zero-argument function call.").raise();
				if (ptree->child)	throw_LHS_lvalue(ptree, true);
				// if static function, psigBase must be NULL
				if (t_func->suppress == UDF_DECL_STATIC && *psigBase)
					throw exception_misuse(*this, t_func, string(ptree->str) + "() : function declared as static cannot be called as a member function.").raise();
				if (t_func->suppress == UDF_DECL_MEMBER && !*psigBase)
					throw exception_misuse(*this, t_func, string(ptree->str) + "() : member function must be called as a member function.").raise();
				CVar* udfBase = (ptree->type == N_STRUCT) ? *psigBase : nullptr;
				PrepareAndCallUDF(ptree, udfBase);
				// if a function call follows N_ARGS, skip it for next_parsible_node
				*psigBase = &Sig;
				if (ptree->alt && (ptree->alt->type == N_ARGS || IsConditional(ptree->alt)))
					ptree = ptree->alt; // to skip N_ARGS
				return get_next_parsible_node(ptree);
			}
			else
			{
				if (emsg.empty())
				{
					string varname;
					string ex_msg = "Variable or function not available: ";
					if (ptree->type == N_STRUCT) varname = '.';
					varname += ptree->str;
					if (strlen(ptree->str) < 256)
						throw exception_etc(*this, ptree, ex_msg.c_str() + varname).raise();
					else
						throw exception_etc(*this, ptree, ex_msg.c_str() + varname + string("--A UDF name cannot be longer than 255 characters.")).raise();
				}
				else
					throw exception_etc(*this, ptree, emsg.c_str()).raise();
			}
		}
		// Need a case where both cell and strut are used?
		// Right now it's not prohibited, but not properly processed either.
		// Only cell is processed even if a strut has been defined 1/31/2021
		//if (pres->IsGO()) // the variable ptree->str is a GO
		//	Sig = *(*psigBase = pgo = pres);
		if (IsConditional(ptree)) return get_next_parsible_node(ptree);
		Sig = *(*psigBase = pres);
	}
	return get_next_parsible_node(ptree);
}

AstNode* AuxScope::read_nodes(CVar ** psigBase, AstNode* pn)
{
	AstNode* p;
	while (pn)
	{
		// Sig gets the info on the last node after this call.
		// if pn->alt is terminal (not null), it doesn't have to go thru getvariable.
		p = read_node(psigBase, pn);
		if (!p) return pn;
		if (p->type == N_ARGS)
		{
			pheadthisline = NULL;
		}
		else
		{
			if (pn->type==T_ID && pn->alt && pn->alt->type==N_STRUCT) 
				pheadthisline = pn;
			else
				pheadthisline = NULL;
		}
		pn = p;
	}
	return NULL; // shouldn't come thru here; only for the formality
}

/* AuxScope::bind_psig and CNodeProbe::TID_RHS2LHS perform a similar task.
The difference:
	bind_psig binds *psig (already computed) to an existing variable (no new creation of a variable)
	TID_RHS2LHS computes RHS and binds it to a variable, existing or new.
	11/6/2019
*/

void AuxScope::bind_psig(AstNode* pn, CVar* psig)
{ // update psig with newsig
	// if pn is T_ID without alt-->SetVar
	// if pn is N_AGRS or N_STRUCT --> update psig with newsig according to the indices or dot
	assert(pn->type == T_ID);
	if (!pn->alt)
	{
		SetVar(pn->str, psig);
	}
	else
	{
		assert(pn->alt->type == N_STRUCT);
		if (is_reserved_class_member_name(pn->alt->str))
			throw exception_misuse(*this, pn->alt, string(".") + pn->alt->str + " is reserved for internal class metadata.").raise();
		CVar* pbasesig = GetVariable(pn->str, pn);
		SetVar(pn->alt->str, psig, pbasesig);
	}
}

CVar* AuxScope::TID(AstNode* pnode, AstNode* pRHS, CVar* psig)
{
	if (pnode)
	{
		char ebuf[256] = {};
		CVar * psigBase = psig;
		AstNode* pLast = read_nodes(&psigBase, pnode); // that's all about LHS.
		AstNode* lhsCopy = nullptr;
		if (psigBase && psigBase->IsGO())
			return psigBase;
		else	return &Sig;
	}
	return &Sig;
}

static CVar* GetGOVariable(const AuxScope& ths, const char* varname, CVar* pvar)
{ // To retrieve a GO variable.
  // For a single element, returns its pointer
  // For a array GO, create a container showing the pointers of the elements and return its pointer
	try {
		CVar* pout(NULL);
		vector<CVar*> GOs;
		if (pvar)
			GOs = pvar->struts.at(varname);
		else
			GOs = ths.GOvars.at(varname);
		// If the retrieved GOs is a size of 1, return the front element pointer
		// OK to return it even if the retrieved GOs is a GO container
		if (GOs.size() == 1)
			return GOs.front();
		//return the newly created container for multiple GOs
//		return MakeGOContainer(GOs);
		return NULL;
	}
	catch (out_of_range oor)
	{
		throw exception_etc(ths, ths.node, "GetGOVariable() should be called when varname is sure to exist in GOvars").raise();
	}
}

CVar* AuxScope::GetGlobalVariable(const AstNode* pnode, const char* varname)
{
	auto it = pEnv->pseudo_vars.find(varname);
	if (it != pEnv->pseudo_vars.end())
	{
		vector<CVar> dummy;
		(*it).second.func(this, pnode, dummy);
	}
	else
	{
		map<string, vector<CVar*>>::iterator jt = EngineRuntime::glovar.find(varname);
		if (jt == EngineRuntime::glovar.end())
			return NULL;
		if ((*jt).second.front()->IsGO())
		{
			return NULL; // just for now 8/16/2019
		}
		else
		{
			Sig = *(*jt).second.front();
		}
	}
	return &Sig;
}

CVar* AuxScope::GetVariable(const char* varname, const AstNode* pnode, CVar* pvar)
{ //To retrive a variable from a workspace pvar is NULL (default)
  //To retrive a member variable, specify pvar as the base variable
  // pnode is necessary to pass the info on current the Compute() task for exception
 // For multiple GO's, calls GetGOVariable()
	string fullvarname = "";
	CVar* pout(NULL);
	if (!varname)
		throw exception_etc(*this, pnode, "GetVariable(): NULL varname").raise();
	if (pvar)
	{
		if (is_reserved_class_member_name(varname))
			throw exception_misuse(*this, pnode, string(".") + varname + " is reserved for internal class metadata.").raise();
		if (pvar->strut.find(varname) != pvar->strut.end())
			pout = &pvar->strut.at(varname);
		else if (pvar->struts.find(varname) == pvar->struts.end())
			return NULL;
		fullvarname += '.';
		fullvarname += varname;
	}
	else
	{
		if (Vars.find(varname) != Vars.end())
			pout = &Vars.at(varname);
		else {
			auto pit = pEnv->pseudo_vars.find(varname);
			if (pit != pEnv->pseudo_vars.end()) {
				vector<CVar> dummy;
				pit->second.func(this, pnode, dummy);
				return &Sig;
			}
			else if (GOvars.find(varname) == GOvars.end())
				return NULL;
		}
		fullvarname = varname;
	}
	if (pout) return pout;
	return GetGOVariable(*this, varname, pvar);
}

void AuxScope::PrepareAndCallUDF(const AstNode* pCalling, CVar* pBase, CVar* pStaticVars)
{
	if (!pCalling)
		throw exception_etc(*this, nullptr, "Null call node in PrepareAndCallUDF().").raise();
	if (!pCalling->str)
		throw exception_etc(*this, pCalling, "p->str null pointer in PrepareAndCallUDF(p,...)").raise();
	const std::string callingName = pCalling->str;
	std::string lookupName = callingName;
	std::transform(lookupName.begin(), lookupName.end(), lookupName.begin(), ::tolower);
	std::string baseLookup = u.base;
	if (baseLookup.empty() && u.t_func_base && u.t_func_base->str)
		baseLookup = u.t_func_base->str;
	std::transform(baseLookup.begin(), baseLookup.end(), baseLookup.begin(), ::tolower);
	const int callingType = pCalling->type;
	// Only keep pending assignment metadata when this UDF call is the whole RHS root.
	if (!(u.pending_assign_lhs && u.pending_assign_rhs_call == pCalling)) {
		u.pending_assign_lhs = nullptr;
		u.pending_assign_rhs_call = nullptr;
	}
	// Check if the same udf is called during debugging... in that case Script shoudl be checked and handled...

	// Checking the number of input args used in the call
	size_t nargs = 0;
	if (pCalling->alt)
		for (auto pp = pCalling->alt->child; pp; pp = pp->next)
			nargs++;
	// Keep the child frame bound to the same runtime object.
	// Using a stack-local EngineRuntime here becomes dangling when debugging
	// pauses via exception unwind and resume happens later.
	son.reset(new AuxScope(pEnv));
	son->u = u;
	son->u.title = callingName;
	son->u.debugstatus = null;
	son->lhs = lhs;
	son->level = level + 1;
	son->baselevel.front() = baselevel.back();
	son->dad = this; // necessary when debugging exists with step (F10), the step can continue in tbe calling AuxScope without breakpoints. --=>check 7/25
//	son->fpmsg = fpmsg;
	if (GOvars.find("?foc") != GOvars.end()) son->GOvars["?foc"] = GOvars["?foc"];
	if (GOvars.find("gcf") != GOvars.end())	son->GOvars["gcf"] = GOvars["gcf"];
	// Keep lookup precedence aligned with ReadUDF(): local function first, then global UDF.
	bool resolved = false;
	if (callingType == N_STRUCT && pBase)
	{
		std::string class_key;
		if (get_object_class_key(pBase, class_key))
		{
			auto cfd = pEnv->classes.find(class_key);
			if (cfd != pEnv->classes.end())
			{
				auto mfd = cfd->second.methods.find(lookupName);
				if (mfd != cfd->second.methods.end())
				{
					auto udftree = pEnv->udf.find(mfd->second);
					if (udftree != pEnv->udf.end() && udftree->second.uxtree)
					{
						son->u.t_func = udftree->second.uxtree;
						son->u.t_func_base = son->u.t_func;
						son->u.base = mfd->second;
						resolved = true;
					}
				}
			}
		}
	}
	// A receiver-qualified call (obj.method()) is resolved by the receiver's class above.
	// The caller's local subfunctions must not override it; they only apply to unqualified calls.
	if (!resolved && !baseLookup.empty()) {
		auto udftreeBase = pEnv->udf.find(baseLookup);
		if (udftreeBase != pEnv->udf.end()) {
			auto itLocal = udftreeBase->second.local.find(lookupName);
			if (itLocal != udftreeBase->second.local.end()) {
				son->u.t_func_base = udftreeBase->second.uxtree;
				son->u.base = baseLookup;
				son->u.t_func = itLocal->second.uxtree;
				if (!son->u.t_func || !son->u.t_func_base) {
					ostringstream msg;
					msg << "UDF parse tree is null for function \"" << callingName << "\".";
					throw exception_etc(*this, pCalling, msg.str()).raise();
				}
				resolved = true;
			}
		}
	}
	if (!resolved)
	{
		auto udftree = pEnv->udf.find(lookupName);
		if (udftree != pEnv->udf.end()) {
			son->u.t_func = (*udftree).second.uxtree;
			if (!son->u.t_func)
			{
				ostringstream msg;
				msg << "UDF parse tree is null for function \"" << callingName << "\".";
				throw exception_etc(*this, pCalling, msg.str()).raise();
			}
			son->u.t_func_base = son->u.t_func;
			if (!son->u.t_func->str)
			{
				ostringstream msg;
				msg << "UDF base metadata missing for function \"" << callingName << "\".";
				throw exception_etc(*this, pCalling, msg.str()).raise();
			}
			son->u.base = son->u.t_func->str;
			resolved = true;
		}
	}
	if (!resolved)
	{
		auto udftree2 = pEnv->udf.find(baseLookup); // if this is to be a local udf, base should be ready through a previous iteration.
		if (udftree2 == pEnv->udf.end())
			throw exception_etc(*this, pCalling, "PrepareCallUDF():supposed to be a local udf, but AstNode with that name not prepared").raise();
		son->u.t_func_base = (*udftree2).second.uxtree;
		son->u.base = baseLookup; // this way, base can maintain through iteration.
		auto itLocal = udftree2->second.local.find(lookupName);
		if (itLocal == udftree2->second.local.end() || !itLocal->second.uxtree)
		{
			ostringstream msg;
			msg << "Undefined local function \"" << callingName << "\" in \"" << u.base << "\".";
			throw exception_etc(*this, pCalling, msg.str()).raise();
		}
		son->u.t_func = itLocal->second.uxtree;
	}
	if (!son->u.t_func || !son->u.t_func_base)
		throw exception_etc(*this, pCalling, "UDF parse tree is null.").raise();
	const bool class_method = son->u.t_func->suppress == UDF_DECL_MEMBER;
	if (class_method && !(callingType == N_STRUCT && pBase))
		throw exception_misuse(*this, pCalling, string(callingName) + "() : member function must be called as a member function.").raise();
	if (!class_method && callingType == N_STRUCT)
		nargs += 1; // non-class dot call injects the object as the first formal arg
	son->node = son->u.t_func_base->child->next;
	son->node = son->u.t_func->child->next;
	//output argument string list
	son->u.argout.clear();
	AstNode* pOutParam = son->u.t_func->alt;
	ostringstream oss;
	if (pOutParam) {
		if (pOutParam->type == N_VECTOR)
		{
			if (pOutParam->str)
				pOutParam = ((AstNode*)pOutParam->str)->alt;
			else
				pOutParam = pOutParam->alt;
			for (AstNode* pf = pOutParam; pf; pf = pf->next)
				son->u.argout.push_back(pf->str);
		}
		else
		{
			oss << "TYPE=" << pOutParam->type << "PrepareCallUDF():UDF output should be alt and N_VECTOR";
			throw exception_etc(*this, pCalling, oss.str()).raise();
		}
	}
	AstNode* pf, * pa;	 // formal & actual parameter; pa is for this, pf is for son
	//Checking requested output arguments vs formal output arguments
	size_t nargout = 0;
	if (lhs)
	{
		if (lhs->type == N_VECTOR) {
			for (AstNode* tp = ((AstNode*)lhs->str)->alt; tp; tp = tp->next, nargout++) {}
		}
		else
			nargout = (int)son->u.argout.size(); // not applicable; as of oct 2022, all udf calls with output arg is N_VECTOR on LHS
		if (nargout > (int)son->u.argout.size()) {
			oss << son->u.t_func->str << ": max output arguments in the udf def: " << son->u.argout.size() << ", requested: " << nargout;
			throw exception_etc(*this, pCalling, oss.str()).raise();
		}
	}
	// input parameter binding
	pa = pCalling->alt;
	//If the line invoking the udf res = udf(arg1, arg2...), pa points to arg1 and so on
	son->u.nargin = 0;
	if (pa && pa->type == N_ARGS)
		pa = pa->child;
	if (!class_method && callingType == N_STRUCT)
		son->u.nargin = 1; // non-class dot call injects object into first formal arg
	//If the line invoking the udf res = var.udf(arg1, arg2...), binding of the first arg, var, is done separately via pBase. The rest, arg1, arg2, ..., are done below with pf->next
	pf = son->u.t_func->child->child;
	if (class_method && pBase)
	{
		// Expose current member values as local vars so class methods can read/write
		// members without requiring an explicit receiver prefix.
		for (auto& it : pBase->strut)
		{
			if (is_reserved_class_member_name(it.first))
				continue;
			son->SetVar(it.first.c_str(), &it.second);
		}
	}
	if (!class_method && pBase && callingType==N_STRUCT) {
		if (!pf || !pf->str) {
			ostringstream msg;
			msg << "Object-style call requires at least one formal input parameter in UDF \"" << son->u.t_func->str << "\".";
			throw exception_etc(*this, pCalling, msg.str()).raise();
		}
		son->SetVar(pf->str, pBase);
		pf = pf->next;
	}
	//if this is for udf object function call, put that psigBase for pf->str and the rest from pa
	for (; pa && pf; pa = pa->next, pf = pf->next)
	{
		CVar tsig = Compute(pa);
		//if (tsig.IsGO())
		//	son->SetVar(pf->str, pgo); // variable pf->str is created in the context of son
		//else
			son->SetVar(pf->str, &tsig); // variable pf->str is created in the context of son
		son->u.nargin++;
	}
	if (nargs > son->u.nargin)
	{
		oss << "Excessive input arguments specified (expected " << son->u.nargin << ", given " << nargs << ") :";
		oss << son->u.t_func->str;
		throw exception_etc(*this, pCalling, oss.str()).raise();
	}
	//son->u.nargin is the number of args specified in udf
	if (u.debugstatus == step_in) son->u.debugstatus = step_in;
//	xscope.push_back(son.get());
	// Keep each UDF's own breakpoint table. Overwriting the callee with caller breakpoints
	// prevents breakpoints set on stepped-into child UDFs from ever triggering.
	//son->SetVar("_________",pStaticVars); // how can I add static variables here???
	son->CallUDF(pCalling, pBase, nargout);
	if (class_method && pBase)
	{
		// Copy back values for existing members that were updated in class method scope.
		// A formal parameter can never share a member name (rejected at class load), so every
		// member-named local in this scope is the member itself.
		for (auto& it : pBase->strut)
		{
			auto vt = son->Vars.find(it.first);
			if (vt != son->Vars.end())
				it.second = vt->second;
		}
	}
	FinalizeChildUDFCall();
	u.pending_assign_lhs = nullptr;
	u.pending_assign_rhs_call = nullptr;
}

void AuxScope::FinalizeChildUDFCall()
{
	if (!son)
		return;
	// Each UDF call must publish a fresh output bundle.
	// Without clearing SigExt here, repeated multi-output calls can bind stale values.
	SigExt.clear();

	if (son->u.argout.empty())
		Sig.Reset();
	else if (son->u.argout.size() >= 1) {
		Sig = son->Vars[son->u.argout.front()];
		for (auto it = son->u.argout.begin(); it != son->u.argout.end(); it++) {
			unique_ptr<CVar> pt = make_unique<CVar>(son->Vars[*it]);
			SigExt.push_back(move(pt));
		}
	}
	if ((son->u.debugstatus == step || son->u.debugstatus == continu) && u.debugstatus == null)
	{ // no b.p set in the main udf, but in these conditions, as the local udf is finishing, the step should continue in the main udf, or debugstatus should be set progress, so that the debugger would be properly exiting as it finishes up in CallUDF()
		if (son->u.debugstatus == step) // b.p. set in a local udf
			u.debugstatus = step;
		else // b.p. set in other udf
			u.debugstatus = progress;
	}
	if (son->GOvars.find("?foc") != son->GOvars.end()) GOvars["?foc"] = son->GOvars["?foc"];
	if (son->GOvars.find("gcf") != son->GOvars.end()) GOvars["gcf"] = son->GOvars["gcf"];
	u.pLastRead = NULL;
	if (pgo) pgo->functionEvalRes = true;
	Sig.functionEvalRes = true;
//	xscope.pop_back(); // move here????? to make purgatory work...
	son.reset();
}

void AuxScope::CompletePendingAssignmentAfterDebugResume()
{
	if (!u.pending_assign_lhs)
		return;

	// Parent RHS evaluation was interrupted by debugger pause.
	// Complete the deferred LHS binding now from finalized Sig/SigExt.
	if (u.pending_assign_lhs->type == N_VECTOR) {
		// [out1, out2, ...] = udf(...)
		outputbinding(u.pending_assign_lhs);
		lhs = nullptr;
	}
	else {
		// x = udf(...)
		SetVar(u.pending_assign_lhs->str, &Sig);
	}

	u.pending_assign_lhs = nullptr;
	u.pending_assign_rhs_call = nullptr;
}

multimap<CVar, AstNode*> AuxScope::register_switch_cvars(const AstNode* pnode, vector<int>& undefined)
{
	multimap<CVar, AstNode*> out;
	// This evaluates the udf and computes all case keys for switch..case... loops.
	AstNode* p, * _pnode = (AstNode*)pnode;
	for (; _pnode; _pnode = _pnode->next)
	{
		if (_pnode->type == T_SWITCH)
		{
			for (p = _pnode->alt; p && p->next; p = p->next->alt)
			{
				if (p->type == N_ARGS)
				{
					for (AstNode* pa = p->child; pa; pa = pa->next)
					{
						const CVar tsig2 = Compute(pa);
						out.emplace(tsig2, p->next);
					}
				}
				else if (p->type == T_OTHERWISE)
					break;
				else
				{
					try {
						CVar tsig2 = Compute(p);
						out.emplace(tsig2, p->next);
					}
					catch (const AuxScope_exception& e)
					{
						string emsg = e.outstr;
						string estr = e.tidstr;
						int line = e.line;
						line++; line--;
						undefined.push_back(e.line);
					}
				}
			}
		}
	}
	return  out;
}

AstNode* AuxScope::ReadUDF(string& emsg, const string& udf_filename)
{
	// returns node for the UDF, if it exists.
	if (udf_filename.empty()) return NULL;
	if (udf_filename.size() > 255) return NULL; //MR 1
	emsg.clear();
	AstNode* pout;
	if (pEnv->udf.empty())
	{ // Read aux private functions
	}
	//local functions have precedence; i.e., if fun1() has myloc() in it, the file myloc.aux will not be searched.
	auto udf_finder = pEnv->udf.find(u.base);
	if (udf_finder != pEnv->udf.end())
	{
		map<string, UDF>::iterator jt = udf_finder->second.local.find(udf_filename);
		if (jt != udf_finder->second.local.end())
			return jt->second.uxtree;
	}
	// Reopen the original file, even if the working directory or search path changed.
	string fullpath;
	FILE* auxfile;
	udf_finder = pEnv->udf.find(udf_filename);
	if (udf_finder != pEnv->udf.end())
	{
		const auto& cached = udf_finder->second;
		if (cached.sourcePath.empty())
			return cached.uxtree;
		// Recursive calls must use the same tree and local functions as their caller.
		for (auto frame = this; frame; frame = frame->dad)
			if (frame->u.t_func_base == cached.uxtree)
				return cached.uxtree;
		fullpath = cached.fullname;
		auxfile = fopen(cached.sourcePath.c_str(), "rt");
		if (!auxfile)
			return cached.uxtree;
	}
	else
	{
		auxfile = fopen_from_path(udf_filename, "aux", fullpath);
		if (!auxfile)
			return NULL;
	}
	string filecontent;
	if (GetFileText(auxfile, filecontent) <= 0)
	{// File reading error or empty file
		emsg = string("Cannot read specified udf or script file ") + udf_filename;
		fclose(auxfile);
		return NULL;
	}
	fclose(auxfile);
	// if udf exists and filecontent is still the content, use it
	auto udftree = pEnv->checkout_udf(udf_filename, filecontent);
	if (udftree)
		pout = udftree; // should be the same
	else
	{ // if not, register or re-register the udf with the new content
		if (!(pout = pEnv->checkin_udf(udf_filename, fullpath, filecontent, emsg)))
		{ // parsing error in udf file
			emsg += " in " + fullpath;
			auto fd = pEnv->udf.find(udf_filename);
			if (fd != pEnv->udf.end())
				pEnv->udf.erase(fd);
			return NULL; // error caught here
		}
	}
	//pout->child should be ID_LIST
	if (!pout->child->child && pout->suppress == UDF_DECL_REGULAR) // function takes no input argument
		pout->suppress = UDF_DECL_STATIC;
	return pout;
}

static map <int, string> stringSplit(const string& in, const string& delim)
{
	map <int, string> out;
	size_t pos0 = 0;
	size_t pos = in.find_first_of(delim);
	string next = in;
	int line = 2;
	auto extract = next.substr(pos0, pos);
	while (pos != string::npos) {
		pos0 = pos + delim.size() - 1;
		next = next.substr(pos0);
		pos = next.find_first_of(delim);
		extract = next.substr(0, pos);
		if (!extract.empty())
			out[line] = extract;
		line++;
	}
	return out;
}

AstNode* AuxScope::RegisterUDF(const AstNode* p, const char* fullfilename, const string& filecontent)
{
	//Deregistering takes place during cleaning out of pEnv i.e., ~EngineRuntime()
	string udf_filename = get_name_only(fullfilename);
	transform(udf_filename.begin(), udf_filename.end(), udf_filename.begin(), ::tolower);
	AstNode* pnode4Func = (AstNode*)((p->type == N_BLOCK) ? p->next : p);
	string namefrompnode = pnode4Func->str;
	transform(namefrompnode.begin(), namefrompnode.end(), namefrompnode.begin(), ::tolower);
	if (namefrompnode != udf_filename) // pnode4Func is NULL for local function call and it will crash.....8/1/
	{
		auto it = pEnv->udf.find(p->str);
		if (it != pEnv->udf.end())	pEnv->udf.erase(pEnv->udf.find(p->str));
		string emsg = string(udf_filename + " vs ") + pnode4Func->str;
		throw exception_etc(*this, p, string("inconsistent function name: ") + emsg).raise();
	}
	vector<int> undefined;
	auto vv = register_switch_cvars(pnode4Func->child->next->next, undefined);

	auto& entry = pEnv->udf[udf_filename];
	if (entry.fullname != fullfilename || entry.sourcePath.empty())
		entry.sourcePath = filesystem::absolute(fullfilename).string();
	entry.uxtree = pnode4Func;
	entry.fullname = fullfilename;
	entry.local.clear();
	entry.content = filecontent.c_str();
	entry.switch_case = vv;
	entry.switch_case_undefined = undefined;

	for (AstNode* pp = pnode4Func->next; pp; pp = pp->next)
	{// if one or more local functions exists
		UDF loc;
		loc.uxtree = pp;
		namefrompnode = pp->str;
		transform(namefrompnode.begin(), namefrompnode.end(), namefrompnode.begin(), ::tolower);
		loc.fullname = fullfilename;
		loc.content = "see base function for content";
		entry.local[namefrompnode] = loc;
	}
	entry.lines = stringSplit(entry.content, "\n\r");
	return pnode4Func;
}

#if !defined(MAX_PATH)
#define MAX_PATH          260
#endif

FILE* AuxScope::fopen_from_path(const string& fname, const string& ext, string& fullfilename)
{ // in in out
	char extension[MAX_PATH] = {0};
#ifdef _WIN32
	char drive[64], dir[MAX_PATH], filename[MAX_PATH];
	_splitpath(fname.c_str(), drive, dir, filename, extension);
#else
	strcpy(extension, get_ext_only(fname).c_str());
#endif
	string _fname(fname), _ext(ext);
	transform(_ext.begin(), _ext.end(), _ext.begin(), ::tolower);
	char fopenopt[4];
	if (_ext == "txt" || _ext == "aux") strcpy(fopenopt, "rt");
	else			strcpy(fopenopt, "rb");
	size_t pdot = fname.rfind('.');
	if ((pdot == fname.npos || pdot < fname.length() - 4) && !extension[0])
		_fname += "." + ext;

#ifdef _WIN32
	if (drive[0] + dir[0] > 0)
#else
	if (fname.find('/') != string::npos)
#endif
	{ // if path is included in fname, open with fname
		fullfilename = _fname;
		return fopen(_fname.c_str(), fopenopt);
	}
	else {
		string ofname(_fname);
		// search fname in AuxPath, beginning with current working directory
		fullfilename =                       _fname;
		FILE* file = fopen(fullfilename.c_str(), fopenopt);
		if (!file)
		{
			for (auto path : pEnv->AuxPath)
			{
				fullfilename = path + _fname;
				file = fopen(fullfilename.c_str(), fopenopt);
				if (file) return file;
			}
		}
		return file;
	}
}

AstNode* EngineRuntime::checkin_udf(const string& udfname, const string& fullpath, const string& filecontent, string& emsg)
{
	AstNode* pout = NULL;
	if (first_code_line_starts_with_keyword(filecontent, "method") ||
		first_code_line_starts_with_member_function(filecontent))
	{
		emsg = "Standalone UDF files cannot start with \"method\" or \"member function\". Use \"function\" for a UDF or place a \"method\" inside a class definition.";
		return NULL;
	}
	AuxScope qscope(this);
	qscope.script = udfname;
	transform(qscope.script.begin(), qscope.script.end(), qscope.script.begin(), ::tolower);
	udf[qscope.script].newrecruit = true;
	auto udftree = qscope.makenodes(filecontent);
	if (udftree)
	{
		qscope.node = udftree;
		auto fn = udftree->type == N_BLOCK ? udftree->next : udftree;
		if (!fn || fn->type != T_FUNCTION)
		{
			emsg = "Expected a function declaration";
			return NULL;
		}
		pout = qscope.RegisterUDF(qscope.node, fullpath.c_str(), filecontent);
		// The following should be after all the throws. Otherwise, the UDF AST will be dangling.
		// To prevent de-allocation of the AST of the UDF when qscope goes out of AuxScope.
		if (qscope.node->type == N_BLOCK)
			qscope.node->next = NULL;
		else
			qscope.node = NULL;
		return pout;
	}
	else
		emsg = qscope.emsg;
	return NULL;
}

AstNode* EngineRuntime::checkout_udf(const string& udfname, const string& filecontent)
{
	// if udfname is present in the environment AND
	//    the content is the same as filecontent
	// returns xtree
	// otherwise NULL

	//assumption: udfname is all lower case
	if (udf.find(udfname) != udf.end())
	{
		if (udf[udfname].content == filecontent)
			return udf[udfname].uxtree;
	}
	return NULL;
}

//RECOMMENDED CONSTRUCTOR 1  7/8/2017
AuxScope::AuxScope(EngineRuntime* env) // Use this constructor for auxlab. env has been defined prior to this.
{
	init();
	pEnv = env;
}
//RECOMMENDED CONSTRUCTOR 2  7/8/2017
//Now (10/10/2018), if this is used not for the temporary variable during func in AuxFunc.cpp, then the validity of commenting out dad = src->dad; should be checked.
AuxScope::AuxScope(const AuxScope* src)
{
	init();
	Sig = src->Sig;
	Vars = src->Vars;
	GOvars = src->GOvars;
	u = src->u;
	if (src) {
		pEnv = src->pEnv;
	}
	else
		pEnv = new EngineRuntime(22050);
	ends = src->ends;
	level = src->level;
	pLast = src->pLast;
	//pgo = src->pgo;
	//Script = src->Script;
	//pLast = src->pLast;
	//inTryCatch = src->inTryCatch;
}


void AuxScope::init()
{
	node = NULL;
	statusMsg = "";
	done = false;
	nodeAllocated = false;
	fBreak = false;
	fContinue = false;
	fExit = false;
	
	pLast = NULL;
	son = NULL;
	dad = NULL;
	lhs = NULL;

	pgo = NULL;
	Tick0 = 1;
	level = 1;
	baselevel.push_back(level);
}

AuxScope& AuxScope::SetVar(const char* name, CVar* prhs, CVar* pBase)
// To do--chanage CVar *prhs to const CVar &tsig and make sure the second arg is the const, target signal to use
//to do so, improve the case of prhs->GetFs() == 3, so that prhs is not changed, let's think about it how.
//11/6/2019
{// NULL pBase --> name will be the variable in the workspace.
 //non-NULL pBase --> pBase is a class variable. name will be a member variable under pBase.
	if (!pBase) // top AuxScope
	{
		forget_assignment(name);
		map<string, CVar>::iterator it = Vars.find(name);
		map<string, vector<CVar*>>::iterator jt = GOvars.find(name);
		if (prhs->IsGO()) // name and prhs should be fed to GOvars
		{
			//gca, gcf shouldn't be "push_backed" but instead replaced.
			if (!strcmp(name, "gca") || !strcmp(name, "gcf"))
				GOvars[name].clear();
			if (jt != GOvars.end())  GOvars.erase(jt);
			if (prhs->GetFs() == 3)
			{
				if (prhs->nSamples == 1)
				{
					prhs = (CVar*)(INT_PTR)prhs->value();
					GOvars[name].push_back(prhs);
				}
				else
					for (unsigned int k = 0; k < prhs->nSamples; k++)
						GOvars[name].push_back((CVar*)(INT_PTR)prhs->buf[k]);
			}
			else
				GOvars[name].push_back(prhs);
			if (it != Vars.end()) Vars.erase(it);
		}
		else // name and prhs should be fed to Var
		{
			Vars[name] = *prhs; // if any part of prhs is ghost, it should make it real (because once it loses the scope, references on LHS will be corrupted) 1/6/2022
			if (jt != GOvars.end())  GOvars.erase(jt);
		}
	}
	else
	{
		if (is_reserved_class_member_name(name))
			return *this;
		if (!class_has_declared_member(pEnv, pBase, name))
			throw exception_misuse(*this, nullptr, string("Cannot add undeclared member .") + name + " to class object.").raise();
		if (prhs->IsGO()) // name and prhs should be fed to struts
		{
			// Previous one should be cleared.
			// I wonder if this clear() would cause an issue
			// What has the SetVar convention been for GO 1/3/2021
			pBase->struts[name].clear();
			pBase->struts[name].push_back(prhs);
			auto it = pBase->strut.find(name);
			if (it != pBase->strut.end()) pBase->strut.clear();
		}
		else // name and prhs should be fed to strut
		{
			pBase->strut[name] = *prhs;
			auto jt = pBase->struts.find(name);
			if (jt != pBase->struts.end())  pBase->struts[name].clear();
		}
	}
	return *this;
}

string EngineRuntime::path_delimited_semicolon()
{
	string out;
	for (auto s : AuxPath)
		out += s + ';';
	return out;
}

void EngineRuntime::AddPath(const string& path0)
{
	auto path = path0;
	trim(path, string("\r \n\t"));
	if (!path.empty())
	{
#ifdef _WIN32
		transform(path.begin(), path.end(), path.begin(), ::tolower);
#endif
		trimr(path, DIRMARKER);
		if (path.back() != DIRMARKER) path += DIRMARKER;
		auto fd = find(AuxPath.begin(), AuxPath.end(), path);
		if (fd == AuxPath.end())
			AuxPath.push_back(path);
	}
}

int EngineRuntime::RemovePath(const string& path0)
{
	auto path = path0;
	trim(path, string("\r \n\t"));
	if (!path.empty())
	{
#ifdef _WIN32
		transform(path.begin(), path.end(), path.begin(), ::tolower);
#endif
		trimr(path, DIRMARKER);
		if (path.back() != DIRMARKER) path += DIRMARKER;
		auto fd = find(AuxPath.begin(), AuxPath.end(), path);
		if (fd != AuxPath.end())
			AuxPath.erase(fd);
		return fd == AuxPath.end(); // if not found return 1;
	}
	return 0;
}

string AuxScope::makefullfile(const string& fname, string extension)
{
	string fullfilename;
#ifdef _WIN32
	char drive[64], dir[MAX_PATH], file[MAX_PATH], ext[MAX_PATH];
	_splitpath(fname.c_str(), drive, dir, file, ext);
	if (drive[0] == 0 && dir[0] == 0) // no directory info or current directory
	{
		fullfilename = get_current_dir();
		fullfilename += fname;
	}
	else if (drive[0] == 0 && !strcmp(dir, ".\\")) // no directory info or current directory
	{
		fullfilename = get_current_dir();
		fullfilename += file;
		fullfilename += ext;
	}
	else
		fullfilename = fname;
	// if the target extension is not specified, add default extension
	if (!ext[0] && !extension.empty())
		fullfilename += extension;
#else
	fullfilename = fname;
	if (!fname.empty() && fname[0] != DIRMARKER)
	{
		fullfilename = preferred_relative_base_dir(pEnv->AuxPath);
		if (fname.rfind("./", 0) == 0)
			fullfilename += fname.substr(2);
		else
			fullfilename += fname;
	}
	if (get_ext_only(fullfilename).empty() && !extension.empty())
		fullfilename += extension;
#endif
	return fullfilename;
}

unsigned long AuxScope::tic()
{ // tic toc gives away time elapsed in milliseconds (approximately)
	struct timespec ts;
	timespec_get(&ts, TIME_UTC);
	Tick0 = (intmax_t)ts.tv_sec * 1000;
	double ms = ts.tv_nsec / (double)1000000.;
	Tick0 += (int)ms;
	return Tick0;
}

unsigned long AuxScope::toc(const AstNode* p)
{
	if (Tick0 == 1)
		throw exception_etc(*this, p, "toc called without tic").raise();
	struct timespec ts;
	timespec_get(&ts, TIME_UTC);
	Tick1 = (intmax_t)ts.tv_sec * 1000;
	double ms = ts.tv_nsec / (double)1000000.;
	Tick1 += (int)ms;
	Tick1 -= Tick0;
	return Tick1;
}

CVar* AuxScope::NodeVector(const AstNode* pn)
{
	// vector should not allow string, cell, or audio object.
	// Also it should not allow struct or structs and not GO
	// scalar, bool, complex OK
	// Inspect each element. After the first element, nRows is established
	// If any subsequent element produces different nRows, throw
	// If the first element is bool, all the other must be bool
	// If the first element is real, continue as real.
	//    (if any subsequent element is complex, make a new vector as a complex)
	// If the first element is complex, continue as complex
	// If the first element is a GO, all must be GO.

	AstNode* p = pn->str ? (AstNode*)pn->str : (AstNode*)pn;
	CVar* psig0, * psig;
	bool GO0, GO = false;
	unsigned int ngroups0, ngroups = 0;
	vector<bool> bbuf;
	vector<auxtype> dbuf;
	vector<complex<auxtype>> cbuf;
	unsigned int nCount = 0;
	for (p = p->alt; p; p = p->next, nCount++)
	{
		psig = Compute(p);
		blockString2(*this, pn, *psig);
		//		blockTemporal(pn, *psig);
//		GO = blockCell_allowGO(pn, *psig);
		ngroups = psig->nGroups; // first number of rows
		auto type = psig->type();
		if (!nCount) {
			if (!p->next) return &(Sig = *psig); // if only single item, return here
			//if (psig->IsGO()) {
			//	if (psig->GetFs() == 3)
			//		for (unsigned int k = 0; k < psig->nSamples; k++) dbuf.push_back(psig->buf[k]);
			//	else
			//		dbuf.push_back((auxtype)(INT_PTR)pgo); // psig is the address of Sig, which is a copy; pgo is correct 9/28/2020
			//}
			else if (psig->IsBool())
				for (unsigned int k = 0; k < psig->nSamples; k++) bbuf.push_back(psig->logbuf[k]);
			else if (psig->IsComplex())
				for (unsigned int k = 0; k < psig->nSamples; k++) cbuf.push_back(psig->cbuf[k]);
			else
				for (unsigned int k = 0; k < psig->nSamples; k++) dbuf.push_back(psig->buf[k]);
		}
		else
		{ // if this is not the first, check with history
			if (!psig->type()) continue;
			if (ngroups0 != ngroups)
				throw exception_etc(*this, pn, "Attempting to append an element with a different row count from existing one.").raise();
			if (GO ^ GO0)
				throw exception_etc(*this, pn, "Attempting to append a GO to a non-Go array.").raise();
			// if bool it must be bool throughout
			if (!bbuf.empty())
			{
				if (psig->IsBool() && !psig->IsGO())
					for (unsigned int k = 0; k < psig->nSamples; k++) bbuf.push_back(psig->logbuf[k]);
				else
					throw exception_etc(*this, pn, "Attempting to append a non-bool element to a bool array").raise();
			}
			else
			{
				//if (psig->IsGO()) {
				//	if (psig->GetFs() == 3)
				//		for (unsigned int k = 0; k < psig->nSamples; k++) dbuf.push_back(psig->buf[k]);
				//	else
				//		dbuf.push_back((auxtype)(INT_PTR)pgo);
				//}
				//else 
				if (psig->IsBool() && !psig->IsGO())
					throw exception_etc(*this, pn, "Attempting to append a bool element to a non-bool array").raise();
				else if (!cbuf.empty())
				{
					if (psig->IsComplex())
						for (unsigned int k = 0; k < psig->nSamples; k++) cbuf.push_back(psig->cbuf[k]);
					else
						for (unsigned int k = 0; k < psig->nSamples; k++) cbuf.push_back(psig->buf[k]);
				}
				else
				{ // dbuf must be non-empty
					if (psig->IsComplex())
					{
						//convert it to a complex array and clear dbuf
						for (auto v : dbuf) cbuf.push_back(v);
						for (unsigned int k = 0; k < psig->nSamples; k++) cbuf.push_back(psig->cbuf[k]);
						dbuf.clear();
					}
					else
						for (unsigned int k = 0; k < psig->nSamples; k++) dbuf.push_back(psig->buf[k]);
				}
			}
		}
		GO0 = GO;
		psig0 = psig;
		ngroups0 = ngroups;
	}
	CVar out;
	if (!bbuf.empty())
	{
		out.UpdateBuffer((unsigned)bbuf.size());
		out.MakeLogical();
		int k = 0;
		for (auto v : bbuf) out.logbuf[k++] = v;
	}
	else if (!cbuf.empty())
	{
		out.UpdateBuffer((unsigned)cbuf.size());
		out.SetComplex();
		int k = 0;
		for (auto v : cbuf) out.cbuf[k++] = v;
	}
	else
	{
		out.UpdateBuffer((unsigned)dbuf.size());
		out.bufType = 'R';
		int k = 0;
		for (auto v : dbuf) out.buf[k++] = v;
	}
	//Do something about nColumn
	if (GO) out.SetFs(3);
	return &(Sig = out);
}

CSignals AuxScope::gettimepoints(CTimeSeries* pobj, const AstNode* pnode)
{ // assume: pnode type is N_TIME_EXTRACT
	auxtype endpoint;
	AstNode *p1 = (AstNode*)pnode->child;
	AstNode *p2 = p1 ? (AstNode*)p1->next : NULL;
	if (p1 && p2)
	{
		int unitMask = 0;
		int hasBare = 0;
		if (p1->type == T_NUMBER)
		{
			if (p1->suppress) unitMask |= p1->suppress;
			else hasBare = 1;
		}
		if (p2->type == T_NUMBER)
		{
			if (p2->suppress) unitMask |= p2->suppress;
			else hasBare = 1;
		}
		if (hasBare && unitMask)
		{
			if (count_time_unit_bits(unitMask) != 1)
				throw exception_etc(*this, pnode, "Skipped time unit is invalid when mixed units are used.").raise();
			double scale = unit_mask_to_ms_scale(unitMask);
			if (p1->type == T_NUMBER && p1->suppress == 0) p1->dval *= scale;
			if (p2->type == T_NUMBER && p2->suppress == 0) p2->dval *= scale;
		}
		if (p1->type == T_NUMBER) p1->suppress = 0;
		if (p2->type == T_NUMBER) p2->suppress = 0;
	}
	CTimeSeries* pts = pobj;
	for (; pts; pts = pts->chain)
		endpoint = pts->CSignal::endt();
	ends.push_back(endpoint);
	auto psig = Compute(pnode->child);
	if (!psig->IsScalar())
		throw exception_misuse(*this, pnode, "Time marker should be scalar", 1);
	CSignals out;
	out.UpdateBuffer(2);
	out.buf[0] = psig->value();
	psig = Compute(pnode->child->next);
	if (!psig->IsScalar())
		throw exception_misuse(*this, pnode, "Time marker should be scalar", 2);
	out.buf[1] = psig->value();
	ends.pop_back();
	return out;
}

CVar* AuxScope::NodeMatrix(const AstNode* pnode)
{ //[x1; x2]  if for a stereo audio signal, both x1 and x2 must be audio
	// if none of these elements are audio, it can have multiple rows [x1; x2; x3; .... xn]. But these elements must be the same length.
	AstNode* p = ((AstNode*)pnode->str)->alt;
	CVar esig, tsig;
	if (!p) return &(Sig = CVar());
	tsig = Compute(p);
	blockCellStruct2(*this, pnode, tsig);
	auto tp = tsig.type();
	int audio = 0;
	if (ISAUDIO(tp)) audio = 1;
	else if (ISTSEQ(tp)) audio = 10;
	else if (ISSTRING(tp) || ISSCALAR(tp) || ISVECTOR(tp)) audio = -1;
	if (audio == 0 && !p->next)
		return &Sig.Reset();
	CVar* psig = &tsig;
	unsigned int k(1);
	if (audio >= 0)
	{
		if (!p->next) // must be audio > 0
		{
			CSignals* nullnext = new CSignals(tsig.GetFs());
			tsig.SetNextChan(*nullnext);
		}
		else
		{
			if (p->next->alt && p->next->alt->type == N_STRUCT && p->next->alt == pnode->tail) // in the last loop, if p->alt is structure and the same as pnode->tail; i.e., the "dot" operation applies to the matrix, not the vector, so, Compute(p), which tries to apply the dot opeartor to the vector through N_VECTOR, shouldn't be called. The matrix-wide dot operation should be handled at the bottom. 4/17/2018
				p->next->alt = NULL;
			esig = Compute(p->next);
			blockCellStruct2(*this, pnode, esig);
			if (audio == 0 && (ISAUDIO(esig.type()) || ISTSEQ(esig.type())))
			{
				if (p->next->next)	throw exception_etc(*this, pnode, "Currently two channels or less for audio signals or t-series are allowed.").raise();
				/* e.g. [; noise(30)] — first row is an empty vector: tsig is fs==1, nSamples==0.
				   SetNextChan on that does not yield a stereo audio object; mirror [noise(30);] which uses
				   CSignals(tsig.GetFs()) for the silent channel. */
				if (tsig.IsEmpty())
				{
					tsig = CSignals(esig.GetFs());
					blockCellStruct2(*this, pnode, tsig);
				}
				tsig.SetNextChan(esig);
			}
			else if (audio > 0)
			{
				if (p->next->next)	throw exception_etc(*this, pnode, "Currently two channels or less for audio signals or t-series are allowed.").raise();
				if (esig.GetType() != tsig.GetType())
					throw exception_etc(*this, pnode, "Signal type, Audio(or t - series), must be the same in both channels.").raise();
				tsig.SetNextChan(esig);
			}
		}
	}
	else
	{
		for (p = p->next; p; p = p->next, k++) {
			if (!p->next && p->alt && p->alt->type == N_STRUCT && p->alt == pnode->tail) // in the last loop, if p->alt is structure and the same as pnode->tail; i.e., the "dot" operation applies to the matrix, not the vector, so, Compute(p), which tries to apply the dot opeartor to the vector through N_VECTOR, shouldn't be called. The matrix-wide dot operation should be handled at the bottom. 4/17/2018
				p->alt = NULL;
			esig = Compute(p);
			if (!esig.IsEmpty() && tsig.Len() != esig.Len()) throw exception_etc(*this, pnode, "All groups must have the same length for 2-D data. (All rows must be the same length in the matrix)").raise();
			tsig += &esig;
			tsig.nGroups += esig.nGroups;
		}
	}
	return &(Sig = tsig);
}

CVar* AuxScope::Dot(AstNode* p, CVar* psig)
{ // apply dot operator to Sig that was computed from the previous node
	// At this point, p is alt from a previous node and should not have child (i.e., RHS);
	// therefore, lhs should not be updated here.
	CVar* psigBase = psig;
	read_nodes(&psigBase, p);
	//if (psigBase->IsGO() && psigBase->GetFs() != 3) return pgo;
	//else
		return &Sig;
}

void AuxScope::Transpose(const AstNode* pnode, AstNode* p)
{
	Compute(p);
	Sig.transpose();
}

void AuxScope::Concatenate(const AstNode* pnode, AstNode* p)
{
	ostringstream oss;
	CVar tsig = Compute(p->next);
	// When tsig is TEMPORAL, should Sig become TEMPORAL? For now, let's clear the TEMPORAL property
	tsig.tmark = 0.;
	Compute(p);
	uint16_t a = tsig.type();
	uint16_t b = Sig.type();
	if (!(a & TYPEBIT_CELL) && !(b & TYPEBIT_CELL))
	{
		if (b > 0 && a >> 2 != b >> 2)
			throw exception_etc(*this, p, "Different object type between LHS and RHS. Can't concatenate.").raise();
		//Check rejection conditions
		if (tsig.nSamples * Sig.nSamples > 0) // if either is empty, no rejection
		{
			if (tsig.nGroups != Sig.nGroups && tsig.Len() != Sig.Len())
				throw exception_etc(*this, p->next, "To concatenate, the second operand must have the same number of elements or the same number of groups (i.e., rows) ").raise();
		}
		//For matrix, Group-wise (i.e., row-wise) concatenation
		if (Sig.nGroups > 1 && Sig.Len() != tsig.Len())
		{ //  append row-wise
			unsigned int len0 = Sig.Len();
			Sig.UpdateBuffer(Sig.nSamples + tsig.nSamples);
			unsigned int len1 = Sig.Len();
			unsigned int lent = tsig.Len();
			for (unsigned int k, kk = 0; kk < Sig.nGroups; kk++)
			{
				k = Sig.nGroups - kk - 1;
				memcpy(Sig.buf + len1 * k, Sig.buf + len0 * k, sizeof(auxtype) * len0);
				memcpy(Sig.buf + len1 * k + len0, tsig.buf + lent * k, sizeof(auxtype) * lent);
			}
		}
		else
		{ // Sig and tsig have both row and column counts, concatenation is done here... at the end of row--making more rows withthe same column counts (not row-wise concatenating)
			if (Sig.nGroups > 1) Sig.nGroups += tsig.nGroups;
			if (Sig.type() == 0 && tsig.next) {
				CSignals temp;
				Sig.SetNextChan(temp);
			}
			Sig += &tsig;
			Sig.MergeChains();
		}
	}
	else
	{
		if (a & TYPEBIT_CELL || !(b & TYPEBIT_CELL))
			throw exception_etc(*this, p, "2nd op is cell; 1st op is not.").raise();
		if (b & TYPEBIT_CELL)
		{
			if (a & TYPEBIT_CELL)
			{
				for (size_t k = 0; k < tsig.cell.size(); k++)
					Sig.cell.push_back(tsig.cell[(int)k]);
			}
			else
				Sig.cell.push_back(tsig);
		}
	}
}

CVar* AuxScope::ConditionalOperation(const AstNode* pnode, AstNode* p)
{
	//	why pgo = NULL; ?
	// pgo should be reset right after all Compute calls so upon exiting ConditionalOperation
	// it shouldn't have any lingering pgo.
	// pgo is supposed to be used only temporarily-- to relay go to the next step and it shouldn't linger too long.
	// then at some point it may incorrectly try to process the GO when it is not about GO.
	// 2/5/2019
	CVar rsig;
	uint16_t t1, t2;
	// Logical operations are allowed for a struct or cell object based on the head obj
	// TODO--other operations (arithmetic, @, >> etc) should be the same... allow struct or cell based on the head obj
	switch (pnode->type)
	{
	case '<':
	case '>':
	case T_LOGIC_LE:
	case T_LOGIC_GE:
	case T_LOGIC_EQ:
	case T_LOGIC_NE:
		rsig = Compute(p->next);
		Compute(p);
		// if at least one of the operands is zero-length, throw
		if (Sig.nSamples == 0 || rsig.nSamples == 0)
			throw exception_etc(*this, pnode, "Logical operation not applicable to a null obj.").raise();
		t1 = rsig.type();
		t2 = Sig.type();
		// If one is string-plus, the other one must be also string-plus
		if (ISSTRINGG(t1) ^ ISSTRINGG(t2))
			throw exception_etc(*this, pnode, "String obj is compared with non-string object.").raise();
		// If one is bool-plus, the other one must be also bool-plus
		if (ISBOOLG(t1) ^ ISBOOLG(t2))
			throw exception_etc(*this, pnode, "Boolean obj is compared with non-Boolean object.").raise();
		//		blockCellStruct2(*this, pnode, rsig);
		pgo = NULL;
		Sig.LogOp(rsig, pnode->type);
		if (ISSTRINGG(t1)) { // for string operation, Sig still has fs of 2. Update it with fs=1. SetFs() won't work because it sets bufBlockSize back to the real size
			CVar out;
			out.MakeLogical();
			out.UpdateBuffer(Sig.nSamples - 1);
			memmove(out.logbuf, Sig.logbuf, out.nSamples);
			Sig = out;
		}
		break;
	case T_LOGIC_NOT:
		// bufType of a or b should be 'R' 'B' or 'L'
		Sig = Compute(p);
		if (Sig.bufType!='R' && Sig.bufType != 'L' && Sig.bufType != 'B')
			throw exception_etc(*this, pnode, "Logical reverse can be only applied to a real, byte or logical object.").raise();
		if (Sig.nSamples == 0)
			throw exception_etc(*this, pnode, "Logical operation not applicable to a null obj.").raise();
		Sig.MakeLogical();
		Sig.LogOp(rsig, pnode->type); // rsig is a dummy for func signature.
		break;
	case T_LOGIC_AND:
	case T_LOGIC_OR:
		// a && b, a || b --> if either a or b is a scalar, the output length is the length of the other one
		// if none of them is a scalar, the output length is the shorter of a or b
		// bufType of a or b should be 'R' 'B' or 'L'
		rsig = Compute(p->next);
		Compute(p);
		if ((Sig.bufType != 'R' && Sig.bufType != 'L' && Sig.bufType != 'B') ||
			(rsig.bufType != 'R' && rsig.bufType != 'L' && rsig.bufType != 'B'))
			throw exception_etc(*this, pnode, "Logical reverse can be only applied to a real, byte or logical object.").raise();
		if (Sig.nSamples == 0 || rsig.nSamples == 0)
			throw exception_etc(*this, pnode, "Logical operation not applicable to a null obj.").raise();
		Sig.LogOp(rsig, pnode->type);
		break;
	default:
		//Coming here: if and([1 1]) statement; end
		return TID((AstNode*)pnode, NULL);
		//		Compute(pnode);
		break;
	}
	//	return Sig;
		//Need this instead of return Sig to cover
		// if (a==[1 4 5]).and statement; end
	//At this point, need to clear struct or cell from Sig
	Sig.strut.clear();
	Sig.progressive.reset();
	Sig.cell.clear();
	return TID(pnode->alt, NULL, &Sig);
}

CVar* AuxScope::SetLevel(const AstNode* pnode, AstNode* p)
{
	CVar sigRMS, refRMS, dB = Compute(p->next);
	// if tsig is scalar -- apply it across the board of Sig
	// if tsig is two-element vector -- if Sig is stereo, apply each; if not, take only the first vector and case 1
	// if tsig is stereo-scalar, apply the scalar to each L and R of Sig. If Sig is mono, ignore tsig.next
	// if tsig is tseq, it must have the same chain and next structure (exception otherwise)
	auto tp = dB.type();
	if (p->type == '@')
	{// trinary
		// types for scalar tsq TYPEBIT_TEMPO_ONE+1, TYPEBIT_TEMPO_CHAINS+1, or TYPEBIT_MULTICHANS+TYPEBIT_TEMPO_ONE+1, TYPEBIT_MULTICHANS+TYPEBIT_TEMPO_CHAINS+1
		// mask the first two hex digits (and forget about TYPEBIT_MULTICHANS) then compare
		if ( (tp & 0x00FF) == TYPEBIT_TEMPO_ONE + 1 || (tp & 0x00FF) == TYPEBIT_TEMPO_CHAINS + 1) // scalar time sequence
			throw exception_etc(*this, pnode, "sig @ ref @ level ---- level cannot be time sequence.").raise();
		refRMS <= Compute(p->child->next);
		auto tp2 = refRMS.type();
		if (!ISAUDIO(tp2))
			throw exception_etc(*this, pnode, "sig @ ref @ level ---- ref must be an audio signal.").raise();
		refRMS.RMS(); // this should be called here, once another Compute is called refRMS.buf won't be valid
		Compute(p->child);
		sigRMS <= Sig;
		sigRMS.RMS();
		sigRMS -= refRMS;
	}
	else
	{
		Sig = Compute(p);
		sigRMS <= Sig;
		if ((tp & 0x00FF) == TYPEBIT_TEMPO_ONE + 1 || (tp & 0x00FF) == TYPEBIT_TEMPO_CHAINS + 1) // scalar time sequence
		{// for tseq leveling, % operator is used.
			for (CTimeSeries* p = &dB; p; p = p->chain)
				p->buf[0] = powf(10, p->buf[0] / 20.);
			for (CTimeSeries* p = dB.next; p; p = p->chain)
				p->buf[0] = powf(10, p->buf[0] / 20.);
			Sig % dB;
			return &Sig;
		}
		// sig @ level
		// if sig is chained, level is applied across all chains
		// i.e., currently there's no simple way to specify chain-specific levels 6/17/2020

		// A known hole in the logic here---if dB is stereo but first channel is scalar
		// and next is chained, or vice versa, this will not work
		// Currently it's difficult to define dB that way (maybe possible, but I can't think about an easy way)
		// A new, simpler and intuitive way to define T_SEQ should be in place
		// before fixing this hole.  10/7/2019

		//Being fixed.... but need further checking
		//6/17/2020
		if (dB.chain || (dB.next && dB.next->chain))
			sigRMS = sigRMS.evoke_getval(&CSignal::RMS);
		else
			sigRMS.RMS(); // this should be called before another Compute is called (then, refRMS.buf won't be valid)
	}
	//Reject dB if empty, if string, or if bool
	if (dB.IsEmpty() || dB.IsString() || dB.IsBool())
		throw exception_etc(*this, pnode, "Target_RMS_dB after @ must be a real value.").raise();
	if (dB.nSamples > 1 && !dB.next)
		dB.SetNextChan(CSignals(dB.buf[1]));
	sigRMS = dB - sigRMS;
	Sig | sigRMS;
	return &Sig;
}

double AuxScope::find_endpoint(const AstNode* p, const CVar &var)
{  // p is the node the indexing starts (e.g., child of N_ARGS... wait is it also child of conditional p?
	if (p->next) // first index in 2D
		return (double)var.nGroups;
	else
		return (double)var.nSamples;
}

void AuxScope::interweave_indices(CVar& isig, CVar& isig2, unsigned int len)
{
	CVar out;
	out.UpdateBuffer(isig.nSamples * isig2.nSamples);
	out.nGroups = isig.nGroups;
	for (size_t p = 0; p < isig.nSamples; p++)
		for (unsigned int q = 0; q < isig2.nSamples; q++)
		{
			out.buf[p * isig2.nSamples + q] = (isig.buf[p] - 1) * len + isig2.buf[q];
		}
	isig = out;
}

void AuxScope::index_array_satisfying_condition(CVar& isig)
{ // input: isig, logical array
  // output: isig, a new array of indices satisfying the condition
	CTimeSeries* p = &isig;
	CVar out;
	CTimeSeries* p_out = &out;
	while (p)
	{
		int count = 0;
		for (unsigned int k = 0; k < p->nSamples; k++)
			if (p->logbuf[k]) count++;
		CSignal part;
		part.UpdateBuffer(count);
		part.nGroups = p->nGroups;
		part.tmark = p->tmark;
		count = 0;
		for (unsigned int k = 0; k < p->nSamples; k++)
			if (p->logbuf[k]) part.buf[count++] = k + 1;
		*p_out = part;
		p = p->chain;
		if (p)
		{
			p_out->chain = new CTimeSeries;
			p_out = p_out->chain;
		}
	}
	isig = out;
}

CVar* AuxScope::InitCell(const AstNode* pnode, AstNode* p)
{
	try {
		AuxScope temp(this); // temp is used to protect Sig
		int count = 0;
		// x={"bjk",noise(300), 4.5555}
		for (; p; count++, p = p->next)
			;
		p = pnode->child;
		Sig.Reset(1);
		Sig.cell.reserve(count);
		for (; p; p = p->next)
			Sig.appendcell(temp.Compute(p));
		if (pnode->str)
			SetVar(pnode->str, &Sig);
		return &Sig;
	}
	catch (const AuxScope_exception& e) {
		throw exception_etc(*this, pnode, e.getErrMsg());
	}
}

bool AuxScope::checkcond(const AstNode* p)
{
	ConditionalOperation(p, p->child);
	if (!Sig.IsScalar())	throw exception_etc(*this, p, "Logical operation applied to a non-scalar.").raise();
	if (Sig.IsLogical())
		return Sig.logbuf[0];
	else
		return Sig.value() != 0.;
}

void AuxScope::switch_case_handler(const AstNode* pnode)
{
	// if switch is first encountered, take care of switch_case_undefined
	multimap<CVar, AstNode*> more;
	vector<int> less = pEnv->udf[u.base].switch_case_undefined;
	AstNode* p = pnode->alt;
	for (; p && p->next && !less.empty(); p = p->next->alt)
	{
		if (p->line == less.front())
		{
			pLast = p; // to show the error line correctly inside the switch block
			more.emplace(Compute(p), p->next);
			auto fd = find(less.begin(), less.end(), p->line);
			less.erase(fd);
		}
	}
	pLast = pnode;
	//check if there's a duplicate
	//first is there a duplicate within more?
	for (auto mi = more.begin(); mi != more.end(); mi++)
	{
		auto va = (*mi).first;
		for (auto mj = next(mi, 1); mj != more.end(); mj++)
		{
			bool b1 = (*mi).first < (*mj).first;
			bool b2 = (*mj).first < (*mi).first;
			if (!b1 && !b2)
			{
				ostringstream out;
				out << "case duplates detected -- line " << (*mi).second->line - 1 << "and line " << (*mj).second->line - 1;
				throw exception_etc(*this, pnode, out.str());
			}
		}
	}
	// check more against pEnv->udf[u.base].switch_case
	for (auto ck = more.begin(); ck != more.end(); ck++)
	{
		auto fd = pEnv->udf[u.base].switch_case.find((*ck).first);
		if (fd != pEnv->udf[u.base].switch_case.end())
		{ // duplicate found. Is it in the same switch range?
			int a = (*ck).second->line;
			int endline = (*ck).second->line + 1;
			if (pnode->next)
				endline = pnode->next->line;
			if ((*ck).second->line > pnode->line && (*ck).second->line < endline)
			{
				ostringstream out;
				out << "case duplates detected -- line " << (*ck).second->line - 1 << "and line " << (*fd).second->line - 1;
				throw exception_etc(*this, pnode, out.str());
			}
		}
	}
	for (auto ck = more.begin(); ck != more.end(); ck++)
		pEnv->udf[u.base].switch_case.emplace((*ck).first, (*ck).second);
	pEnv->udf[u.base].switch_case_undefined.clear();
}

vector<string> AuxScope::ClearVar(const char *var, CVar *psigBase)
{
	vector<string> out;
	vector<string> vars;
	if (!psigBase)
	{
		auto it = Vars.find(var);
		if (it != Vars.end())
		{
			out.push_back((*it).first);
			forget_assignment(var);
			Vars.erase(it);
		}
	}
	else
	{
		auto it = psigBase->strut.find(var);
		if (it != psigBase->strut.end())
		{
			out.push_back((*it).first);
			psigBase->strut.erase(it);
		}
		else
		{
			auto it = psigBase->struts.find(var);
			if (it != psigBase->struts.end())
			{
				out.push_back((*it).first);
				psigBase->struts.erase(it);
			}
		}
	}
	return out;
}

UDF& UDF::operator=(const UDF& rhs)
{
	if (this != &rhs)
	{
		uxtree = rhs.uxtree;
		fullname = rhs.fullname;
		sourcePath = rhs.sourcePath;
		content = rhs.content;
		DebugBreaks = rhs.DebugBreaks;
		newrecruit = rhs.newrecruit;
	}
	return *this;
}

EngineRuntime& EngineRuntime::operator=(const EngineRuntime& rhs)
{
	if (this != &rhs)
	{
		Fs = rhs.Fs;
		AuxPath = rhs.AuxPath;
		udf = rhs.udf;
		shutdown = rhs.shutdown;
		glovar = rhs.glovar;
		files = rhs.files;
	}
	return *this;
}
