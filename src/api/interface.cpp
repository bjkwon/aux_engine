#include <iostream>
#include <cassert>
#include <vector>
#include <string>
#include <fstream>
#include <string>
#include <iostream>
#include <iterator>
#include <iomanip>
#include <sstream>
#include <cmath>
#include <atomic>
#include <exception>
#include <cctype>
#include <cstring>
#include "AuxScope.h"
#include "AuxScope_exception.h"
#include <auxe/auxe.h>
#include "utils.h"

struct auxContext : AuxScope {};

string path_join(const vector<string>& parts); // support.cpp

string show_preview(const CVar& sig, int display_precision, int display_limit_x, int display_limit_y, int display_limit_bytes);
string show_preview(const AuxScope* ctx, int display_precision, int display_limit_x, int display_limit_y, int display_limit_bytes);

using namespace std;

#define DEFAULT_FS 22050
constexpr int DEFAULT_DISPLAY_LIMIT_STR = 32;

//extern vector<AuxScope*> xscope;
EngineRuntime* pglobalEnv = nullptr;

// AuxObj is an opaque handle in the public API.
// Inside the library we treat it as a pointer to CVar (which also behaves like CSignals/CTimeSeries).
static inline const CVar* asCVar(AuxObj h) {
    return reinterpret_cast<const CVar*>(h);
}

static inline const CSignals* asCSignals(AuxObj h) {
    return reinterpret_cast<const CSignals*>(h);
}

static bool is_hidden_struct_member(const string& name)
{
    return name == "__class";
}

static bool api_is_ident_char(char ch)
{
    unsigned char u = static_cast<unsigned char>(ch);
    return std::isalnum(u) || ch == '_' || ch == '?';
}

static bool api_starts_with_keyword(const std::string& s, size_t i, size_t end, const char* kw)
{
    const size_t n = strlen(kw);
    if (i + n > end) return false;
    if (i > 0 && api_is_ident_char(s[i - 1])) return false;
    for (size_t k = 0; k < n; ++k) {
        if (std::tolower(static_cast<unsigned char>(s[i + k])) != kw[k]) return false;
    }
    if (i + n < s.size() && api_is_ident_char(s[i + n])) return false;
    return true;
}

static bool api_first_code_line_starts_with_keyword(const std::string& src, const char* keyword)
{
    std::stringstream ss(src);
    std::string line;
    while (std::getline(ss, line)) {
        size_t first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos) continue;
        line.erase(0, first);
        size_t last = line.find_last_not_of(" \t\r");
        if (last != std::string::npos)
            line.erase(last + 1);
        if (line.rfind("//", 0) == 0) continue;
        return api_starts_with_keyword(line, 0, line.size(), keyword);
    }
    return false;
}

static size_t api_skip_spaces(const std::string& s, size_t i, size_t end)
{
    while (i < end && (s[i] == ' ' || s[i] == '\t')) ++i;
    return i;
}

static bool api_line_starts_with_member_function(const std::string& line)
{
    if (!api_starts_with_keyword(line, 0, line.size(), "member"))
        return false;
    size_t i = api_skip_spaces(line, 6, line.size());
    return api_starts_with_keyword(line, i, line.size(), "function");
}

static bool api_first_code_line_starts_with_member_function(const std::string& src)
{
    std::stringstream ss(src);
    std::string line;
    while (std::getline(ss, line)) {
        size_t first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos) continue;
        line.erase(0, first);
        size_t last = line.find_last_not_of(" \t\r");
        if (last != std::string::npos)
            line.erase(last + 1);
        if (line.rfind("//", 0) == 0) continue;
        return api_line_starts_with_member_function(line);
    }
    return false;
}

static CVar make_audio_cvar_from_payload(const auxRecordCallbackPayload& payload)
{
    CVar out;
    out.Reset(std::max(payload.sample_rate, 0));
    if (payload.num_channels < 1 || payload.num_channels > 2)
        return out;
    if (payload.interleaved.empty())
        return out;
    if (payload.interleaved.size() % static_cast<size_t>(payload.num_channels) != 0)
        return out;

    const size_t frames = payload.interleaved.size() / static_cast<size_t>(payload.num_channels);
    out.UpdateBuffer(static_cast<unsigned int>(frames));
    if (payload.num_channels == 1) {
        for (size_t i = 0; i < frames; ++i)
            out.buf[i] = payload.interleaved[i];
        return out;
    }

    CSignals right(payload.sample_rate);
    right.UpdateBuffer(static_cast<unsigned int>(frames));
    for (size_t i = 0; i < frames; ++i) {
        out.buf[i] = payload.interleaved[i * 2];
        right.buf[i] = payload.interleaved[i * 2 + 1];
    }
    out.SetNextChan(right);
    return out;
}

struct AudioCallbackSessionState {
    string callback_name;
    AstNode* callback_func = nullptr;
    CVar input_state;
    vector<string> output_names;
    vector<CVar> output_states;
};

static map<AuxScope*, map<uint64_t, AudioCallbackSessionState>> g_record_callback_sessions;

static bool is_reserved_record_handle_member_name(const string& name)
{
    static const set<string> reserved = {
        "type", "id", "devID", "fs", "channels", "dur", "block",
        "durRec", "durLeft", "prog", "active", "paused"
    };
    return reserved.find(name) != reserved.end();
}

// Defined in src/func/fft.cpp
CSignal __fft2(auxtype* buf, unsigned int len, void* pargin, void* pargout);

static DebugAction to_internal_action(auxDebugAction a)
{
    switch (a)
    {
    case auxDebugAction::AUX_DEBUG_NO_DEBUG:   return DebugAction::NoDebug;
    case auxDebugAction::AUX_DEBUG_CONTINUE:   return DebugAction::Continue;
    case auxDebugAction::AUX_DEBUG_STEP:       return DebugAction::Step;
    case auxDebugAction::AUX_DEBUG_STEP_OUT:   return DebugAction::StepOut;
    case auxDebugAction::AUX_DEBUG_STEP_IN:    return DebugAction::StepIn;
    case auxDebugAction::AUX_DEBUG_ABORT_BASE: return DebugAction::AbortToBase;
    default:                   return DebugAction::NoDebug; // safe fallback
    }
}

static string resolve_pause_file_for_frame(const AuxScope* scope)
{
    if (!scope || !scope->pEnv) return "";

    auto it = scope->pEnv->udf.find(scope->u.title);
    if (it != scope->pEnv->udf.end() && !it->second.fullname.empty())
        return it->second.fullname;

    auto ibase = scope->pEnv->udf.find(scope->u.base);
    if (ibase != scope->pEnv->udf.end()) {
        auto ilocal = ibase->second.local.find(scope->u.title);
        if (ilocal != ibase->second.local.end() && !ilocal->second.fullname.empty())
            return ilocal->second.fullname;
        if (!ibase->second.fullname.empty())
            return ibase->second.fullname;
    }

    return scope->u.title;
}

static bool is_statement_pause_candidate(int type)
{
    return type == T_ID
        || type == T_IF
        || type == T_FOR
        || type == T_WHILE
        || type == T_SWITCH
        || type == T_TRY
        || type == T_CATCH
        || type == T_CATCHBACK
        || type == T_BREAK
        || type == T_RETURN
        || type == N_VECTOR
        || type == N_IDLIST;
}

static void find_min_statement_line_gt(const AstNode* p, int line, const AstNode*& best)
{
    for (const AstNode* cur = p; cur; cur = cur->next) {
        if (cur->line > line && is_statement_pause_candidate(cur->type)) {
            if (!best || cur->line < best->line)
                best = cur;
        }
        if (cur->child)
            find_min_statement_line_gt(cur->child, line, best);
        if (cur->alt)
            find_min_statement_line_gt(cur->alt, line, best);
    }
}

static const AstNode* resolve_next_statement_after_line(const AuxScope* scope, int line)
{
    if (!scope || !scope->u.t_func || line <= 0)
        return nullptr;
    const AstNode* root = scope->u.t_func->child ? scope->u.t_func->child->next : nullptr;
    if (!root)
        return nullptr;
    const AstNode* best = nullptr;
    find_min_statement_line_gt(root, line, best);
    return best;
}

static const AstNode* find_enclosing_switch_by_line(const AstNode* root, int line)
{
    if (!root || line <= 0)
        return nullptr;

    const AstNode* best = nullptr;
    for (const AstNode* p = root; p; p = p->next) {
        if (p->type == T_SWITCH) {
            for (const AstNode* c = p->alt; c; c = (c->next ? c->next->alt : nullptr)) {
                const AstNode* body = c->next;
                if (!body) continue;
                AstNode* hit = AuxScope::goto_line(body, line);
                if (hit && hit->line == line) {
                    best = p;
                    break;
                }
            }
        }
        if (const AstNode* inner = find_enclosing_switch_by_line(p->child, line))
            best = inner;
        if (const AstNode* inner = find_enclosing_switch_by_line(p->alt, line))
            best = inner;
    }
    return best;
}

static std::string to_lower_copy(std::string s)
{
    std::transform(s.begin(), s.end(), s.begin(), ::tolower);
    return s;
}

static UDF* resolve_udf_for_breakpoint(AuxScope* frame, const std::string& udfname)
{
    if (!frame || !frame->pEnv) return nullptr;
    auto& env = *frame->pEnv;

    const std::string key = to_lower_copy(udfname);
    auto it = env.udf.find(key);
    if (it != env.udf.end()) {
        return &it->second;
    }

    std::string base = frame->u.base;
    if (base.empty() && frame->u.t_func_base && frame->u.t_func_base->str) {
        base = frame->u.t_func_base->str;
    }
    base = to_lower_copy(base);
    if (base.empty()) return nullptr;

    auto ibase = env.udf.find(base);
    if (ibase == env.udf.end()) return nullptr;

    auto ilocal = ibase->second.local.find(key);
    if (ilocal != ibase->second.local.end()) {
        return &ilocal->second;
    }
    return nullptr;
}

auxContext* aux_init(auxConfig* cfg)
{
    srand((unsigned)time(0));
    if (cfg->sample_rate == 0) cfg->sample_rate = DEFAULT_FS;
    if (cfg->display_limit_str <= 0) cfg->display_limit_str = DEFAULT_DISPLAY_LIMIT_STR;
    pglobalEnv = new EngineRuntime(cfg->sample_rate);
    pglobalEnv->AuxPath = cfg->search_paths;
    pglobalEnv->InitBuiltInFunctions();

    // Wrap the public hook (function pointer) into internal DebugHook (std::function)
    if (cfg->debug_hook)
    {
        auxDebugHook user_hook = cfg->debug_hook; // copy the function pointer
        pglobalEnv->debug_hook = [user_hook](const DebugEvent& ev) -> DebugAction
        {
            auxDebugInfo info;
            auxContext* frame_ctx = reinterpret_cast<auxContext*>(ev.frame);
            info.ctx = &frame_ctx;
            info.line = ev.line;
            info.filename = ev.filename;
            auxDebugAction user_action = user_hook(info);
            return to_internal_action(user_action);
        };
    }
    else
    {
        pglobalEnv->debug_hook = DebugHook{};
    }

    AuxScope * psc = new AuxScope(pglobalEnv);
//    xscope.push_back(psc);
    return (auxContext*)psc;
}

void aux_close(auxContext* ctx)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return ;  // null pointer or environment not initialized
    }
    auto* env = frame->pEnv;
    delete frame; // Join deferred workers before releasing their runtime.
    delete env;
}

string aux_version(auxContext* ctx)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return "";  // null pointer or environment not initialized
    }
    auto& env = *frame->pEnv;
    return env.version;
}

int aux_eval(auxContext** ctx, const string& script, const auxConfig& cfg, string& preview_or_error)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(*ctx);
    if (!*ctx || !frame->pEnv) {
        return -1;  // null pointer or environment not initialized
    }
    try {
        frame->statusMsg.clear();
        auto nodes = frame->makenodes(script);
        if (!nodes)
            throw frame->emsg.c_str();
        frame->node = nodes;
        frame->Compute();
        preview_or_error = show_preview(frame, cfg.display_precision, cfg.display_limit_x, cfg.display_limit_y, cfg.display_limit_bytes);
        return 0;
    } 
    catch (AuxScope* ast) {
        if (ast->u.debugstatus == abort2base) {
            frame->son.reset();
            preview_or_error = "Aborted to base.";
            return (int)auxEvalStatus::AUX_EVAL_ERROR;
        } else if (ast->u.debugstatus == paused) {
            // paused due to breakpoint
            preview_or_error = "(dbg)";
            *ctx = reinterpret_cast<auxContext*>(ast);
            return (int)auxEvalStatus::AUX_EVAL_PAUSED;
        }
        // fallback
        preview_or_error = "Execution interrupted.";
        return (int)auxEvalStatus::AUX_EVAL_ERROR;
    }
    catch (AuxScope_exception e) {
        preview_or_error = e.getErrMsg();
        return 1;
    }
    catch (const char* msg) {
        preview_or_error = msg;
        return 1;
    }
    catch (const std::exception& e) {
        preview_or_error = e.what();
        return 1;
    }
    catch (...) {
        preview_or_error = "Unexpected internal error.";
        return 1;
    }
}

// ===== Helpers using your real classes =====

// Get pointer to channel (CSignals) from a CVar/AuxObj.
// channel_index is 0-based.
static const CSignals* get_channel(const AuxObj& v, int channel_index)
{
    const CSignals* ch = asCSignals(v);
    for (int i = 0; ch && i < channel_index; ++i) {
        ch = ch->next;        // follow CSignals::next
    }
    return ch;
}

static std::string format_time_readable(double ms)
{
    std::ostringstream os;
    os << std::fixed << std::setprecision(1);
    const double v = std::fabs(ms);
    if (v >= 3600000.0)
        os << (ms / 3600000.0) << "h";
    else if (v >= 60000.0)
        os << (ms / 60000.0) << "m";
    else if (v >= 1000.0)
        os << (ms / 1000.0) << "s";
    else
        os << ms << "ms";
    return os.str();
}

static std::string format_ms_range(const CTimeSeries* ch)
{
    if (!ch) return "";
    std::ostringstream oss;
    for (const CTimeSeries* seg = ch; seg; seg = seg->chain) {
        double seg_end = seg->tmark;
        if (seg->GetFs() > 0) {
            seg_end += 1000.0 * static_cast<double>(seg->nSamples) / static_cast<double>(seg->GetFs());
        }
        if (oss.tellp() > 0) oss << " ";
        oss << "(" << format_time_readable(seg->tmark) << "~" << format_time_readable(seg_end) << ")";
    }
    return oss.str();
}

static std::string format_channel_sizes(const CTimeSeries* ch)
{
    if (!ch) return "";
    std::ostringstream oss;
    for (const CTimeSeries* seg = ch; seg; seg = seg->chain) {
        if (oss.tellp() > 0) oss << " ";
        oss << seg->nSamples;
    }
    return oss.str();
}

static std::string format_non_audio_size(const CVar* v)
{
    if (!v) return "";

    const uint16_t t = v->type();
    if (ISNULL(t)) return "0";

    if ((t & TYPEBIT_HANDLE) != 0) {
        const uint64_t len = v->Len();
        if (v->nGroups > 1) {
            return std::to_string(v->nGroups) + "x" + std::to_string(len);
        }
        return std::to_string(len);
    }

    if (ISCELL(t)) {
        return std::to_string(v->cell.size());
    }
    if (ISSTRUT(t)) {
        size_t visible = 0;
        for (const auto& entry : v->strut) {
            if (!is_hidden_struct_member(entry.first))
                ++visible;
        }
        return std::to_string(visible);
    }

    const uint64_t len = v->Len();
    if (v->nGroups > 1) {
        return std::to_string(v->nGroups) + "x" + std::to_string(len);
    }
    return std::to_string(len);
}

static std::string strip_preview_header(const std::string& raw)
{
    const auto nl = raw.find('\n');
    if (nl == std::string::npos) {
        return raw;
    }

    std::string body = raw.substr(nl + 1);
    while (!body.empty() && (body.front() == '\n' || body.front() == '\r')) {
        body.erase(body.begin());
    }
    return body;
}

static std::string collapse_preview_lines(std::string text)
{
    auto trim_line = [](std::string s) {
        const auto b = s.find_first_not_of(" \t\r\n");
        if (b == std::string::npos) return std::string{};
        const auto e = s.find_last_not_of(" \t\r\n");
        return s.substr(b, e - b + 1);
    };

    std::vector<std::string> lines;
    std::string cur;
    for (char c : text) {
        if (c == '\n' || c == '\r') {
            const std::string t = trim_line(cur);
            if (!t.empty()) lines.push_back(t);
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    const std::string last = trim_line(cur);
    if (!last.empty()) lines.push_back(last);

    if (lines.empty()) return {};
    std::ostringstream oss;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (i > 0) oss << " ; ";
        oss << lines[i];
    }
    return oss.str();
}

static std::string truncate_text(const std::string& s, int limit)
{
    if (limit <= 0) return s;
    if (static_cast<int>(s.size()) <= limit) return s;
    return s.substr(0, static_cast<size_t>(limit)) + "...";
}

static std::string format_handle_preview(const CVar* v, int display_precision)
{
    if (!v) return {};

    std::ostringstream oss;
    oss.unsetf(std::ios::floatfield);
    oss.precision(display_precision);
    if (v->nGroups > 1) {
        oss << "[";
        for (uint64_t group = 0; group < v->nGroups; ++group) {
            if (group > 0) oss << "; ";
            for (uint64_t i = 0; i < v->Len(); ++i) {
                if (i > 0) oss << " ";
                oss << v->buf[group * v->Len() + i];
            }
        }
        oss << "]";
        return oss.str();
    }

    if (v->nSamples <= 1) {
        return v->valuestr(display_precision);
    }

    oss << "[";
    for (uint64_t i = 0; i < v->nSamples; ++i) {
        if (i > 0) oss << " ";
        oss << v->buf[i];
    }
    oss << "]";
    return oss.str();
}

// ===== Implementations of public API =====

uint16_t aux_type(const AuxObj& v)
{
    return asCVar(v)->type();
}

bool aux_is_audio(const AuxObj& v)
{
    auto t = asCVar(v)->type();
    return ISAUDIO(t) || ISAUDIOG(t);
}

size_t aux_vector_length(const AuxObj& v)
{
    if (!v) return 0;
    const CVar* cv = asCVar(v);
    const auto t = cv->type();
    if (ISSTRING(t) || ISAUDIO(t) || ISAUDIOG(t))
        return 0;
    if (ISSCALAR(t))
        return 1;
    if (!ISVECTOR(t))
        return 0;
    return static_cast<size_t>(cv->nSamples);
}

size_t aux_copy_vector(const AuxObj& v, auxtype* out, size_t max_len)
{
    if (!v || !out) return 0;
    const size_t len = aux_vector_length(v);
    if (len == 0 || max_len < len)
        return 0;
    const CVar* cv = asCVar(v);
    if (len == 1) {
        out[0] = cv->value();
        return 1;
    }
    const vector<auxtype> values = cv->ToVector();
    if (values.size() != len)
        return 0;
    memcpy(out, values.data(), len * sizeof(auxtype));
    return len;
}

int aux_num_channels(const AuxObj& v)
{
    const CSignals* ch = asCSignals(v);
    int n = 0;
    while (ch) {
        ++n;
        ch = ch->next;
    }
    return n;
}

int aux_num_segments(const AuxObj& v, int channel_index)
{
    const CSignals* ch = get_channel(v, channel_index);
    if (!ch) return 0;

    const CTimeSeries* seg = ch;    // CSignals : CTimeSeries
    int n = 0;
    while (seg) {
        ++n;
        seg = seg->chain;          // follow CTimeSeries::chain
    }
    return n;
}

bool aux_get_segment(const AuxObj& v, int channel_index, int segment_index, AuxSignal& out)
{
    const CSignals* ch = get_channel(v, channel_index);
    if (!ch) return false;

    const CTimeSeries* seg = ch;
    for (int i = 0; seg && i < segment_index; ++i) {
        seg = seg->chain;
    }
    if (!seg) return false;

    out.tmark = seg->tmark;
    out.fs = seg->fs;
    out.nSamples = static_cast<size_t>(seg->nSamples);
    out.buf = seg->buf;      // from body::buf (auxtype*)
    out.nSamples = seg->nSamples;
    out.nGroups = seg->nGroups;
    out.bufType = seg->bufType;
    return true;
}

bool aux_fft_power_db(const AuxObj& v, int channel_index, int start_timeline_sample, int num_timeline_samples, int offset_samples, vector<double>& out_db)
{
    if (!aux_fft_power_db(v, channel_index, start_timeline_sample, num_timeline_samples, offset_samples, out_db, -80.0)) {
        return false;
    }
    for (auto& db : out_db) {
        db = std::min(db, 0.0);
    }
    return true;
}

bool aux_fft_power_db(const AuxObj& v, int channel_index, int start_timeline_sample, int num_timeline_samples, int offset_samples, vector<double>& out_db, double floor_db)
{
    out_db.clear();
    if (num_timeline_samples <= 0) return true;

    const size_t flatLen = aux_flatten_channel_length(v, channel_index);
    if (flatLen == 0) return true;
    vector<auxtype> flat(flatLen, 0.0);
    aux_flatten_channel(v, channel_index, flat.data(), flat.size());

    int fs = 0;
    AuxSignal seg0{};
    if (aux_get_segment(v, channel_index, 0, seg0)) {
        fs = seg0.fs;
    }
    if (fs <= 0) fs = 1;

    CVar sig(fs);
    sig.UpdateBuffer((uint64_t)num_timeline_samples);
    for (int i = 0; i < num_timeline_samples; ++i) {
        const int di = start_timeline_sample + i - offset_samples;
        if (di >= 0 && di < static_cast<int>(flatLen)) {
            sig.buf[i] = flat[static_cast<size_t>(di)];
        } else {
            sig.buf[i] = 0.0;
        }
    }

    vector<CVar> fftArgs;
    fftArgs.emplace_back(CVar(0.));               // use full signal length
    fftArgs.emplace_back(CVar((auxtype)fs));      // keep fs in output object
    CSignals fftOut = sig.evoke_getsig2(__fft2, (void*)&fftArgs, nullptr);

    if (!fftOut.IsComplex() || fftOut.nSamples == 0) {
        return false;
    }

    const size_t bins = static_cast<size_t>(fftOut.nSamples / 2 + 1);
    out_db.assign(bins, floor_db);
    const double n = std::max(1.0, static_cast<double>(sig.nSamples));
    constexpr double kFloor = 1e-12;
    for (size_t k = 0; k < bins; ++k) {
        const double mag = std::abs(fftOut.cbuf[k]);
        double amp = mag / n;
        if (k > 0 && k + 1 < bins) {
            amp *= 2.0; // one-sided amplitude for non-DC/non-Nyquist bins
        }
        out_db[k] = std::max(floor_db, 20.0 * std::log10(std::max(kFloor, amp)));
    }
    return true;
}

/*
* Make a copy of the buf data at the specified time point and the length.
* len is meant to be small enough to make copying of the data buffer easy.
* Used playCallback in audio_play.cpp

bool aux_get_segment_buffer(const AuxObj& v, double tpoint_sec, int len, vector<auxtype>& out1, vector<auxtype>& out2)
{

}
*/
size_t aux_flatten_channel_length(const AuxObj& v, int channel_index)
{
    const CSignals* ch = get_channel(v, channel_index);
    if (!ch) return 0;

    size_t total = 0;
    const CTimeSeries* seg = ch;
    while (seg) {
        total += static_cast<size_t>(seg->nSamples);
        seg = seg->chain;
    }
    return total;
}

size_t aux_flatten_channel(const AuxObj& v, int channel_index, auxtype* out, size_t max_len)
{
    const CSignals* ch = get_channel(v, channel_index);
    if (!ch || !out) return 0;

    size_t written = 0;
    const CTimeSeries* seg = ch;
    while (seg) {
        size_t n = static_cast<size_t>(seg->nSamples);
        if (written + n > max_len) break;

        memcpy(out + written, seg->buf, n * sizeof(auxtype));
        written += n;
        seg = seg->chain;
    }
    return written;
}

int aux_del_var(auxContext* ctx, const string& varname)
{
    auto* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!frame) return -1;
    auto it = frame->Vars.find(varname);
    if (it != frame->Vars.end()) {
        frame->forget_assignment(varname);
        frame->Vars.erase(it);
        return 0;
    }
    auto jt = frame->GOvars.find(varname);
    if (jt != frame->GOvars.end()) {
        frame->GOvars.erase(jt);
        return 0;
    }
    return 1;
}

int aux_get_vars(auxContext* ctx, vector<string>& vars)
{
    auto* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!frame) return -1;
    for (const auto& v : frame->Vars)
        vars.push_back(v.first);
    for (const auto& v : frame->GOvars)
        vars.push_back(v.first);
    return 0;
}

AuxObj aux_get_var(auxContext* ctx, const string& varname)
{
    auto* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!frame) return nullptr;

    auto it = frame->Vars.find(varname);
    if (it != frame->Vars.end()) {
        const CVar* cv = &it->second;
        return reinterpret_cast<AuxObj>(cv);
    }
    auto jt = frame->GOvars.find(varname);
    if (jt == frame->GOvars.end() || jt->second.empty()) return nullptr;
    return reinterpret_cast<AuxObj>(jt->second.front());
}

int aux_set_handle_values(auxContext* ctx, const string& varname, const vector<uint64_t>& ids)
{
    auto* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!frame || varname.empty()) return -1;

    std::function<const CVar*(const CVar&, uint64_t)> find_handle_recursive =
        [&](const CVar& value, uint64_t handle_id) -> const CVar* {
        if (value.IsRuntimeHandle() && ISSCALARG(value.type())) {
            const double rounded = std::round(value.value());
            if (rounded > 0 && std::fabs(value.value() - rounded) < 1e-9 &&
                static_cast<uint64_t>(rounded) == handle_id) {
                return &value;
            }
        }
        for (const auto& entry : value.strut) {
            if (const CVar* found = find_handle_recursive(entry.second, handle_id))
                return found;
        }
        for (const auto& entry : value.cell) {
            if (const CVar* found = find_handle_recursive(entry, handle_id))
                return found;
        }
        return nullptr;
    };

    CVar out;
    out.Reset(1);
    if (!ids.empty()) {
        if (ids.size() == 1) {
            const uint64_t handle_id = ids.front();
            bool cloned_existing = false;
            for (const auto& entry : frame->Vars) {
                if (const CVar* found = find_handle_recursive(entry.second, handle_id)) {
                    out = *found;
                    cloned_existing = true;
                    break;
                }
            }
            if (!cloned_existing)
                out.SetValue(static_cast<auxtype>(handle_id));
        } else {
            out.UpdateBuffer(static_cast<unsigned int>(ids.size()));
            for (size_t i = 0; i < ids.size(); ++i)
                out.buf[i] = static_cast<auxtype>(ids[i]);
        }
        out.MarkHandle(true);
    }
    frame->forget_assignment(varname);
    frame->Vars[varname] = out;
    return 0;
}

bool AuxScope::apply_handle_members(CVar& value, uint64_t handle_id, const map<string, double>& members)
{
    bool updated = false;
    if (value.IsRuntimeHandle() && ISSCALARG(value.type())) {
        const double rounded = std::round(value.value());
        if (rounded > 0 && std::fabs(value.value() - rounded) < 1e-9 &&
            static_cast<uint64_t>(rounded) == handle_id) {
            for (const auto& entry : members) {
                CVar memberValue;
                memberValue.SetValue(static_cast<auxtype>(entry.second));
                value.strut[entry.first] = memberValue;
            }
            updated = true;
        }
    }
    for (auto& entry : value.strut) {
        updated = apply_handle_members(entry.second, handle_id, members) || updated;
    }
    for (auto& entry : value.cell) {
        updated = apply_handle_members(entry, handle_id, members) || updated;
    }
    return updated;
}

int aux_update_runtime_handle_members(auxContext* ctx, uint64_t handle_id, const map<string, double>& members)
{
    auto* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!frame || handle_id == 0 || members.empty()) return -1;

    frame->remember_deferred_handle_members(handle_id, members);
    bool updated = false;
    for (auto& entry : frame->Vars) {
        updated = AuxScope::apply_handle_members(entry.second, handle_id, members) || updated;
    }
    return updated ? 0 : 1;
}

struct auxPlaybackCallbackState : AudioCallbackSessionState {};

std::shared_ptr<auxPlaybackCallbackState> aux_create_playback_callback(AuxObj user)
{
    auto state = std::make_shared<auxPlaybackCallbackState>();
    if (user) state->input_state.strut["user"] = *asCVar(user);
    return state;
}

static int invoke_audio_callback(auxContext** ctx, AudioCallbackSessionState& session,
    const string& callback_name, const auxRecordCallbackPayload& payload, string& preview_or_error,
    bool playback)
{
    auto* frame = reinterpret_cast<AuxScope*>(*ctx);
    if (session.callback_name.empty())
        session.callback_name = callback_name;
    else if (session.callback_name != callback_name) {
        session = AudioCallbackSessionState{};
        session.callback_name = callback_name;
    }

    // Playback can span UDF cache invalidation between timer ticks.
    if (playback || !session.callback_func) {
        string estr;
        session.callback_func = frame->ReadUDF(estr, callback_name);
        if (!session.callback_func) {
            preview_or_error = estr.empty() ? ("Callback function not found: " + callback_name) : estr;
            return 1;
        }
    }

    CVar idx;
    idx.SetValue(static_cast<auxtype>(payload.callback_index));
    session.input_state.strut["?index"] = idx;
    CVar fs;
    fs.SetValue(static_cast<auxtype>(payload.sample_rate));
    session.input_state.strut["?fs"] = fs;
    session.input_state.strut["?data"] = make_audio_cvar_from_payload(payload);

    AuxScope child(frame->pEnv);
    child.u = frame->u;
    child.u.title = callback_name;
    child.u.debugstatus = null;
    child.level = frame->level + 1;
    child.dad = frame;
    child.lhs = nullptr;
    child.u.t_func = session.callback_func;
    child.u.t_func_base = session.callback_func;
    child.u.base = session.callback_func->str ? session.callback_func->str : callback_name;
    child.node = child.u.t_func->child ? child.u.t_func->child->next : nullptr;
    child.u.argout.clear();

    AstNode* pOutParam = child.u.t_func->alt;
    if (pOutParam) {
        if (pOutParam->type == N_VECTOR) {
            if (pOutParam->str)
                pOutParam = ((AstNode*)pOutParam->str)->alt;
            else
                pOutParam = pOutParam->alt;
            session.output_names.clear();
            for (AstNode* pf = pOutParam; pf; pf = pf->next) {
                if (!pf->str) continue;
                static const set<string> playback_members = {
                    "fs", "dur", "prog", "active", "paused", "repeat_left",
                    "underflow_count", "underflow_duration"
                };
                if (playback && playback_members.count(pf->str)) {
                    preview_or_error = "Reserved playback output: " + string(pf->str);
                    return 1;
                }
                if (!playback && is_reserved_record_handle_member_name(pf->str)) {
                    preview_or_error = "Record callback output name '" + string(pf->str) + "' is reserved by recording handles.";
                    return 1;
                }
                child.u.argout.push_back(pf->str);
                session.output_names.push_back(pf->str);
            }
        } else {
            preview_or_error = string(playback ? "Playback" : "Record") + " callback UDF output should be a vector declaration.";
            return 1;
        }
    }
    size_t nargin_expected = 0;
    string input_name;
    for (AstNode* p = child.u.t_func->child; p; p = p->next) {
        if (p->type == N_IDLIST)
            p = p->child;
        if (!p || !p->str)
            continue;
        ++nargin_expected;
        if (input_name.empty())
            input_name = p->str;
    }
    if (nargin_expected > 1) {
        preview_or_error = string(playback ? "Playback" : "Record") + " callback UDF expects too many input arguments.";
        return 1;
    }
    if (!input_name.empty()) {
        child.SetVar(input_name.c_str(), &session.input_state);
        child.u.nargin = 1;
    } else {
        child.u.nargin = 0;
    }

    if (session.output_states.size() < child.u.argout.size())
        session.output_states.resize(child.u.argout.size());
    for (size_t i = 0; i < child.u.argout.size(); ++i)
        child.SetVar(child.u.argout[i].c_str(), &session.output_states[i]);

    preview_or_error.clear();
    try {
        child.CallUDF(session.callback_func, nullptr, child.u.argout.size());
        for (size_t i = 0; i < child.u.argout.size(); ++i) {
            auto it = child.Vars.find(child.u.argout[i]);
            if (it != child.Vars.end())
                session.output_states[i] = it->second;
        }
        return 0;
    }
    catch (AuxScope* ast) {
        if (ast->u.debugstatus == abort2base) {
            preview_or_error = "Aborted to base.";
            return static_cast<int>(auxEvalStatus::AUX_EVAL_ERROR);
        } else if (ast->u.debugstatus == paused) {
            preview_or_error = "(dbg)";
            *ctx = reinterpret_cast<auxContext*>(ast);
            return static_cast<int>(auxEvalStatus::AUX_EVAL_PAUSED);
        }
        preview_or_error = "Execution interrupted.";
        return static_cast<int>(auxEvalStatus::AUX_EVAL_ERROR);
    }
    catch (AuxScope_exception e) {
        preview_or_error = e.getErrMsg();
        return 1;
    }
    catch (const char* msg) {
        preview_or_error = msg ? msg : "Unknown callback error.";
        return 1;
    }
}

int aux_invoke_record_callback(auxContext** ctx,
    uint64_t session_id,
    const string& callback_name,
    const auxRecordCallbackPayload& payload,
    const auxConfig& cfg,
    string& preview_or_error)
{
    if (!ctx || !*ctx)
        return 1;
    AuxScope* frame = reinterpret_cast<AuxScope*>(*ctx);
    if (!frame || !frame->pEnv) {
        preview_or_error = "AUX engine is not initialized.";
        return 1;
    }
    if (callback_name.empty()) {
        preview_or_error = "Callback name is empty.";
        return 1;
    }
    if (session_id == 0) {
        preview_or_error = "Callback session id is invalid.";
        return 1;
    }
    if (payload.num_channels < 1 || payload.num_channels > 2) {
        preview_or_error = "Record callback payload has unsupported channel count.";
        return 1;
    }

    return invoke_audio_callback(ctx, g_record_callback_sessions[frame][session_id], callback_name,
                                 payload, preview_or_error, false);
}

namespace {
bool attach_runtime_handle_member_recursive(CVar& value, uint64_t handle_id, const string& member_name, const CVar& member_value)
{
    bool updated = false;
    if (value.IsRuntimeHandle() && ISSCALARG(value.type())) {
        const double rounded = std::round(value.value());
        if (rounded > 0 && std::fabs(value.value() - rounded) < 1e-9 &&
            static_cast<uint64_t>(rounded) == handle_id) {
            value.strut[member_name] = member_value;
            updated = true;
        }
    }
    for (auto& entry : value.strut) {
        updated = attach_runtime_handle_member_recursive(entry.second, handle_id, member_name, member_value) || updated;
    }
    for (auto& entry : value.cell) {
        updated = attach_runtime_handle_member_recursive(entry, handle_id, member_name, member_value) || updated;
    }
    return updated;
}
} // namespace

int aux_invoke_playback_callback(auxContext* ctx, uint64_t id, const auxPlaybackCallbackSpec& spec,
    const auxPlaybackCallbackPayload& payload,
    map<uint64_t, AuxObj>& graphics, string& error)
{
    graphics.clear();
    const auto& state = spec.state;
    const auto& name = spec.name;
    auto* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!frame || !frame->pEnv || !id || !state || name.empty() || payload.sample_rate <= 0 ||
        payload.num_channels < 1 || payload.num_channels > 2 || payload.interleaved.size() % payload.num_channels ||
        payload.position < 0 || payload.position > payload.total || payload.callback_index < 0) {
        error = "Invalid playback callback payload.";
        return 1;
    }
    auto& fields = state->input_state.strut;
    fields["position"].SetValue(payload.position);
    fields["total"].SetValue(payload.total);
    fields["done"].SetValue(payload.done ? 1.0 : 0.0);
    try {
        const int status = invoke_audio_callback(&ctx, *state, name, payload, error, true);
        if (status) return status;
    } catch (const std::exception& e) {
        error = e.what();
        return 1;
    } catch (AuxScope_exception e) {
        error = e.getErrMsg();
        return 1;
    }
    for (size_t i = 0; i < state->output_names.size(); ++i) {
        const auto& value = state->output_states[i];
        if (value.IsHandle() && value.nSamples == 1 && value.value() > 0 &&
            value.value() < static_cast<double>(UINT64_MAX) && !value.strut.count("active"))
            graphics[static_cast<uint64_t>(value.value())] = reinterpret_cast<AuxObj>(&value);
        for (auto& entry : frame->Vars)
            attach_runtime_handle_member_recursive(entry.second, id, state->output_names[i], value);
    }
    return 0;
}

int aux_attach_record_callback_outputs_to_handle(auxContext* ctx, uint64_t session_id, uint64_t handle_id)
{
    auto* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!frame || !frame->pEnv || session_id == 0 || handle_id == 0)
        return -1;

    auto scopeIt = g_record_callback_sessions.find(frame);
    if (scopeIt == g_record_callback_sessions.end())
        return 1;
    auto sessionIt = scopeIt->second.find(session_id);
    if (sessionIt == scopeIt->second.end())
        return 1;
    if (sessionIt->second.output_states.empty() || sessionIt->second.output_names.empty())
        return 1;
    if (sessionIt->second.output_states.size() < sessionIt->second.output_names.size())
        return 1;

    bool updated = false;
    for (auto& entry : frame->Vars) {
        for (size_t i = 0; i < sessionIt->second.output_names.size(); ++i) {
            updated = attach_runtime_handle_member_recursive(entry.second,
                                                             handle_id,
                                                             sessionIt->second.output_names[i],
                                                             sessionIt->second.output_states[i]) || updated;
        }
    }
    return updated ? 0 : 1;
}

vector<AuxObj> aux_get_cell(auxContext* ctx, const string& varname)
{
    vector<AuxObj> out;
    auto* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!frame) return out;

    auto it = frame->Vars.find(varname);
    if (it == frame->Vars.end()) return out;
    const CVar* cv = &it->second;
    auto t = cv->type();
    if (ISCELL(t)) {
        for (const auto& v : cv->cell)
            out.push_back(reinterpret_cast<AuxObj>(&v));
    }
    return out;
}

map<string, AuxObj> aux_get_struct(auxContext* ctx, const string& varname)
{
    map<string, AuxObj> out;
    auto* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!frame) return out;

    auto it = frame->Vars.find(varname);
    if (it == frame->Vars.end()) return out;
    const CVar* cv = &it->second;
    auto t = cv->type();

    if (ISSTRUT(t)) {
        for (const auto& v : cv->strut)
        {
            if (is_hidden_struct_member(v.first))
                continue;
            out[v.first] = reinterpret_cast<AuxObj>(&v.second);
        }
    }
    return out;
}

AuxObj aux_get_struct_member(AuxObj object, const string& name)
{
    if (!object || is_hidden_struct_member(name)) return nullptr;
    const CVar* value = asCVar(object);
    const auto it = value->strut.find(name);
    return it == value->strut.end() ? nullptr : reinterpret_cast<AuxObj>(&it->second);
}


int aux_describe_var(auxContext* ctx, const AuxObj& v, const auxConfig& cfg, uint16_t& type, string& size, string& preview)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return -1;  // null pointer or environment not initialized
    }
    size.clear();
    if (v == nullptr)
        return 1;
    else
    {
        type = asCVar(v)->type();
        bool string_preview = false;
        if (aux_is_audio(v)) {
            const CSignals* ch1 = get_channel(v, 0);
            const CSignals* ch2 = get_channel(v, 1);

            const std::string s1 = ch1 ? format_channel_sizes(ch1) : "";
            const std::string s2 = ch2 ? format_channel_sizes(ch2) : "";
            if (!s1.empty() && !s2.empty()) size = s1 + " ; " + s2;
            else if (!s1.empty()) size = s1;
            else size = s2;

            const std::string r1 = format_ms_range(ch1);
            const std::string r2 = format_ms_range(ch2);
            if (!r1.empty() && !r2.empty()) {
                preview = r1 + "; " + r2;
            } else if (!r1.empty()) {
                preview = r1;
            } else {
                preview = show_preview(*asCVar(v), cfg.display_precision, cfg.display_limit_x, cfg.display_limit_y, cfg.display_limit_bytes);
            }
        } else {
            const CVar* cv = asCVar(v);
            if ((type & TYPEBIT_HANDLE) != 0) {
                size = format_non_audio_size(cv);
                preview = format_handle_preview(cv, cfg.display_precision);
            } else {
                size = format_non_audio_size(cv);
                if ((type & 0xFFF0) == TYPEBIT_STRING) {
                    preview = truncate_text(cv->str(), cfg.display_limit_str);
                    string_preview = true;
                } else {
                    const std::string raw = show_preview(*cv, cfg.display_precision, cfg.display_limit_x, cfg.display_limit_y, cfg.display_limit_bytes);
                    preview = strip_preview_header(raw);
                    // Scalar previews can be a single-line output where header stripping removes the value.
                    // In that case, keep the raw scalar expression result.
                    if (preview.empty() && (type & 0x000F) == 1) {
                        preview = raw;
                    }
                }
            }
        }
        if (!string_preview) {
            preview = collapse_preview_lines(preview);
        }
        return 0;
    }
}

int aux_preview_current(auxContext* ctx, const auxConfig& cfg, string& preview)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return -1;
    }
    preview = show_preview(frame, cfg.display_precision, cfg.display_limit_x, cfg.display_limit_y, cfg.display_limit_bytes);
    return 0;
}

/*
-1 : bad ctx / udfname / env
2 : UDF not found
1 : no new breakpoints were added(all already existed)
0 : at least one breakpoint was added successfully
*/
int aux_debug_add_breakpoints(auxContext* ctx, const string& udfname, const vector<int>& lines)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return -1;  // null pointer or environment not initialized
    }
    UDF* target = resolve_udf_for_breakpoint(frame, udfname);
    if (!target) {
        return 2; // udfname not found
    }

    if (lines.empty()) {
        return 0; // nothing to add
    }

    auto& breaks = target->DebugBreaks;

    int added = 0;
    for (int line : lines) {
        const int norm = std::abs(line);
        if (norm <= 0) continue;
        if (std::find_if(breaks.begin(), breaks.end(), [norm](int bp) { return std::abs(bp) == norm; }) == breaks.end()) {
            breaks.push_back(norm);
            ++added;
        }
    }

    // 0 = success (at least one added), 1 = nothing changed (all already present)
    return (added == 0) ? 1 : 0;
}

// In order to clear all breakpoints, make lines[0] 0
int aux_debug_del_breakpoints(auxContext* ctx, const string& udfname, const vector<int>& lines)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return -1;  // null pointer or environment not initialized
    }
    UDF* target = resolve_udf_for_breakpoint(frame, udfname);
    if (!target) {
        return 2; // udfname not found
    }

    auto& breaks = target->DebugBreaks;
    if (lines.empty()) {
        return 0; // nothing to do
    }
    // Special case: clear all breakpoints for this UDF
    if (lines[0] == 0) {
        if (breaks.empty()) {
            return 1; // nothing was set to begin with (optional semantics)
        }
        breaks.clear();
        return 0; // success
    }
    int removed = 0;
    for (int line : lines) {
        const int norm = std::abs(line);
        if (norm <= 0) continue;
        auto jt = std::find_if(breaks.begin(), breaks.end(),
            [norm](int bp) { return std::abs(bp) == norm; });
        if (jt != breaks.end()) {
            breaks.erase(jt);
            ++removed;
        }
    }
    if (removed == 0) {
        return 1; // no items in 'lines' matched existing breakpoints
    }
    return 0; // success
}

vector<int> aux_debug_view_breakpoints(auxContext* ctx, const string& udfname, vector<int>& lines)
{
    vector<int> out;
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return out;  // null pointer or environment not initialized; returns with zero length
    }
    UDF* target = resolve_udf_for_breakpoint(frame, udfname);
    if (!target) {
        return out; // udfname not found
    }
    return target->DebugBreaks;
}

int aux_define_udf(auxContext* ctx, const string& udfname, const string& udfpath, string& errstr)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return -1;  // null pointer or environment not initialized
    }
    vector<string> inpath = { udfpath };
    inpath.push_back(udfname + ".aux");
    auto fullpath = path_join(inpath);
    ifstream file(fullpath);
    if (!file.is_open()) {
        errstr = "Error: cannot open ";
        errstr += fullpath;
        return 1;
    }
    string filecontent((istreambuf_iterator<char>(file)), istreambuf_iterator<char>());
    if (file.bad()) {
        errstr = "Error: failed while reading ";
        errstr += fullpath;
        return 1;
    }
    if (api_first_code_line_starts_with_keyword(filecontent, "method") ||
        api_first_code_line_starts_with_member_function(filecontent)) {
        errstr = "Error: Standalone UDF files cannot start with \"method\" or \"member function\". Use \"function\" for a UDF or place a \"method\" inside a class definition.";
        return 1;
    }

    // A backend can define a callback during aux_eval. makenodes releases the
    // scope's previous tree, so the active command must keep its own scope.
    AuxScope parser(frame->pEnv);
    parser.node = parser.makenodes(filecontent);
    if (!parser.node) {
        errstr = "Error: UDF parsing failed. " + parser.emsg;
        return 1;
    }
    parser.RegisterUDF(parser.node, fullpath.c_str(), filecontent);
    // Registration takes ownership of the function tree, excluding its block wrapper.
    if (parser.node->type == N_BLOCK)
        parser.node->next = nullptr;
    else
        parser.node = nullptr;
    return 0;
}

int aux_add_udfpath(auxContext* ctx, const string& udfpath)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return -1;  // null pointer or environment not initialized
    }
    frame->pEnv->AddPath(udfpath);
    return 0;
}

int aux_remove_udfpath(auxContext* ctx, const string& udfpath)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return -1;  // null pointer or environment not initialized
    }
    return frame->pEnv->RemovePath(udfpath);
}

string aux_get_udfpath(auxContext* ctx)
{
    string out;
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return out;  // null pointer or environment not initialized
    }
    for (auto s : frame->pEnv->AuxPath)
        out += s + "\n";
    return out;
}

vector<string> aux_enum_vars(auxContext* ctx)
{
    vector<string> out;
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return out;  // null pointer or environment not initialized
    }
    for (const auto& v : frame->Vars)
        out.push_back(v.first);
    for (const auto& v : frame->GOvars)
        out.push_back(v.first);
    return out;
}

int aux_get_fs(auxContext* ctx)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return -1;  // null pointer or environment not initialized
    }
    return frame->pEnv->Fs;
}

int aux_set_fs(auxContext* ctx, int fs)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return -1;  // null pointer or environment not initialized
    }
    if (fs <= 0) {
        return -2;  // invalid argument
    }
    frame->pEnv->Fs = fs;
    return 0;
}

auxDebugAction  aux_handle_debug_key(auxContext* ctx, const string& instr)
{
	size_t first = instr.find_first_not_of(" \t\n\r");
	size_t last = instr.find_last_not_of(" \t\n\r");
	//if (first == string::npos || last == string::npos)
	//	throw exception_etc(sc, sc.node, "Invalid debugger contol key.").raise();
	//if (first != last)
	//	throw exception_etc(sc, sc.node, "Invalid Debugger contol key.").raise();
	string msg;
	switch (instr.substr(first).front()) {
	case 's':
	case 'S':
		return auxDebugAction::AUX_DEBUG_STEP;
	case 'i':
	case 'I':
		return auxDebugAction::AUX_DEBUG_STEP_IN;
	case 'o':
	case 'O':
		return auxDebugAction::AUX_DEBUG_STEP_OUT;
	case 'c':
	case 'C':
		return auxDebugAction::AUX_DEBUG_CONTINUE;
	case 'x':
	case 'X':
		return auxDebugAction::AUX_DEBUG_ABORT_BASE;
	default:
		msg = "Invalid debugger contol key";
		//throw exception_etc(sc, sc.node, msg).raise();
        return auxDebugAction::AUX_DEBUG_NO_DEBUG;
    }
}

AUXE_API int aux_register_udf(auxContext* ctx, const string& udfname)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return -1;  // null pointer or environment not initialized
    }
    string estr;
    AstNode* t_func = frame->ReadUDF(estr, udfname);
    if (t_func)
        return 0; // inspect t_func for other information.. keep it for later use
    else
        return 1;
}

static bool is_class_method_udf_key(const string& key)
{
    return key.rfind("__class__", 0) == 0;
}

map<string, string> aux_list_udfs(auxContext* ctx)
{
    map<string, string> out;
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return out;
    }
    for (const auto& entry : frame->pEnv->udf) {
        if (!is_class_method_udf_key(entry.first))
            out[entry.first] = entry.second.fullname;
    }
    return out;
}

int aux_forget_udf(auxContext* ctx, const string& udfname)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return -1;
    }
    string key = udfname;
    transform(key.begin(), key.end(), key.begin(), ::tolower);
    if (is_class_method_udf_key(key))
        return 1;
    auto it = frame->pEnv->udf.find(key);
    if (it == frame->pEnv->udf.end())
        return 1;
    // Same as ReadUDF's parse-error path: the entry is erased and its AST is not freed, so any
    // stale AstNode* still held elsewhere stays valid.
    frame->pEnv->udf.erase(it);
    return 0;
}

int aux_install_graphics_backend(auxContext* ctx, const auxGraphicsBackend& backend)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return 1;
    }
    if (!backend.notify) {
        return 1;
    }
    frame->pEnv->graphics_backend = backend;
    return 0;
}

int aux_install_playback_backend(auxContext* ctx, const auxPlaybackBackend& backend)
{
    return aux_install_playback_backend(ctx, backend, nullptr);
}

int aux_install_playback_backend(auxContext* ctx, const auxPlaybackBackend& backend, auxStreamStartHook stream_start)
{
    return aux_install_playback_backend(ctx, backend, stream_start, nullptr);
}

int aux_install_playback_backend(auxContext* ctx, const auxPlaybackBackend& backend,
    auxStreamStartHook stream_start, auxPlaybackCallbackStartHook callback_start)
{
    return aux_install_playback_backend(ctx, backend, stream_start, callback_start, nullptr);
}

int aux_install_playback_backend(auxContext* ctx, const auxPlaybackBackend& backend,
    auxStreamStartHook stream_start, auxPlaybackCallbackStartHook callback_start, auxPlaybackDeviceStartHook device_start)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return 1;
    }
    if (!backend.start) {
        return 1;
    }
    frame->pEnv->playback_backend = backend;
    frame->pEnv->stream_start = stream_start;
    frame->pEnv->callback_start = callback_start;
    frame->pEnv->device_start = device_start;
    return 0;
}

int aux_clear_playback_backend(auxContext* ctx)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return 1;
    }
    frame->pEnv->playback_backend = auxPlaybackBackend{};
    frame->pEnv->stream_start = nullptr;
    frame->pEnv->callback_start = nullptr;
    frame->pEnv->device_start = nullptr;
    return 0;
}

bool aux_has_playback_backend(auxContext* ctx)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    return ctx && frame->pEnv && frame->pEnv->playback_backend.start != nullptr;
}

int aux_clear_graphics_backend(auxContext* ctx)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return 1;
    }
    frame->pEnv->graphics_backend = auxGraphicsBackend{};
    return 0;
}

bool aux_has_graphics_backend(auxContext* ctx)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    return ctx && frame->pEnv && frame->pEnv->graphics_backend.notify != nullptr;
}

int aux_graphics_notify(auxContext* ctx, const auxGraphicsEvent& event, string& errstr)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        errstr = "Graphics backend is not available.";
        return 1;
    }
    auto& backend = frame->pEnv->graphics_backend;
    if (!backend.notify) {
        errstr = "Graphics backend is not installed.";
        return 1;
    }
    return backend.notify(backend.userdata, event, errstr);
}

auxDebugAction aux_debug_resume(auxContext** ctx, auxDebugAction act)
{
    if (!ctx || !*ctx) return auxDebugAction::AUX_DEBUG_ABORT_BASE;

    AuxScope* frame = reinterpret_cast<AuxScope*>(*ctx);
    if (!frame->pEnv) return auxDebugAction::AUX_DEBUG_ABORT_BASE;

    auto abort_to_base_with_error = [&](AuxScope* current, const std::string& msg) -> auxDebugAction {
        AuxScope* base = current ? current : frame;
        while (base && base->dad) base = base->dad;
        if (base) {
            base->emsg = msg;
            base->statusMsg = msg;
            base->son.reset();
            *ctx = reinterpret_cast<auxContext*>(base);
        }
        return auxDebugAction::AUX_DEBUG_ABORT_BASE;
    };

    const bool step_to_caller_next =
        (act == auxDebugAction::AUX_DEBUG_STEP_OUT
            || act == auxDebugAction::AUX_DEBUG_STEP
            || act == auxDebugAction::AUX_DEBUG_STEP_IN);
    // Map public action to internal debugstatus
    switch (act) {
    case auxDebugAction::AUX_DEBUG_STEP:
        frame->u.debugstatus = step;
        break;
    case auxDebugAction::AUX_DEBUG_STEP_IN:
        frame->u.debugstatus = step_in;
        break;
    case auxDebugAction::AUX_DEBUG_STEP_OUT:
        frame->u.debugstatus = step_out;
        break;
    case auxDebugAction::AUX_DEBUG_ABORT_BASE:
        frame->u.debugstatus = abort2base;
        break;
    case auxDebugAction::AUX_DEBUG_CONTINUE:
    default:
        frame->u.debugstatus = progress;
        break;
    }

    try {
        frame->ResumePausedUDF();
        AuxScope* parent = frame->dad;
        if (parent && parent->son.get() == frame) {
            // Capture caller execution-site hints before child finalization mutates state.
            const AstNode* caller_resume = parent->u.pending_assign_rhs_call
                ? parent->u.pending_assign_rhs_call
                : parent->pLast;
            const int caller_line_hint = caller_resume
                ? caller_resume->line
                : parent->u.currentLine;
            const AstNode* caller_next = (parent->pLast && parent->pLast->next
                && parent->pLast->next->line > caller_line_hint)
                ? parent->pLast->next
                : nullptr;
            const AstNode* caller_line_next = nullptr;
            if (parent->u.t_func && caller_line_hint > 0) {
                AstNode* cur = parent->goto_line(parent->u.t_func->child->next, caller_line_hint);
                if (cur && cur->line == caller_line_hint && cur->next
                    && cur->next->line > caller_line_hint)
                    caller_line_next = cur->next;
            }
            const AstNode* caller_strict_next = resolve_next_statement_after_line(parent, caller_line_hint);
            const AstNode* caller_switch_next = nullptr;
            if (parent->u.t_func && caller_line_hint > 0) {
                const AstNode* root = parent->u.t_func->child ? parent->u.t_func->child->next : nullptr;
                const AstNode* sw = find_enclosing_switch_by_line(root, caller_line_hint);
                if (sw && sw->next)
                    caller_switch_next = sw->next;
            }

            parent->FinalizeChildUDFCall();
            parent->CompletePendingAssignmentAfterDebugResume();
            if (step_to_caller_next) {
                const AstNode* pause_node = caller_switch_next ? caller_switch_next : caller_strict_next;
                if (!pause_node)
                    pause_node = caller_next;
                if (!pause_node)
                    pause_node = caller_line_next;
                if (!pause_node)
                    pause_node = caller_resume;

                if (!pause_node && parent->pLast) {
                    pause_node = parent->pLast;
                }
                if (!pause_node && parent->u.t_func && caller_line_hint > 0) {
                    AstNode* cur = parent->goto_line(parent->u.t_func->child->next, caller_line_hint);
                    if (cur && cur->line > 0) {
                        pause_node = cur;
                    }
                }
                if (!pause_node && parent->u.t_func && parent->u.currentLine > 0) {
                    AstNode* cur = parent->goto_line(parent->u.t_func->child->next, parent->u.currentLine);
                    if (cur && cur->line > 0) {
                        pause_node = cur;
                    }
                }
                if (pause_node && caller_line_hint > 0 && pause_node->line <= caller_line_hint) {
                    const AstNode* forced_next = resolve_next_statement_after_line(parent, caller_line_hint);
                    if (forced_next)
                        pause_node = forced_next;
                }

                if (pause_node) {
                    parent->u.paused_line = pause_node->line;
                    parent->u.paused_file = resolve_pause_file_for_frame(parent);
                    parent->u.paused_node = pause_node;
                    parent->u.debugstatus = paused;
                    *ctx = reinterpret_cast<auxContext*>(parent);
                    return auxDebugAction::AUX_DEBUG_NO_DEBUG;
                }
            }
            else {
                // Continue mode must run caller frames to completion (or next pause),
                // not just unwind a single child frame.
                AuxScope* run = parent;
                while (run) {
                    int line_hint = run->u.currentLine;
                    if (run->pLast && run->pLast->line > 0) {
                        line_hint = run->pLast->line;
                    }
                    const AstNode* run_next = (line_hint > 0)
                        ? resolve_next_statement_after_line(run, line_hint)
                        : nullptr;
                    if (run_next) {
                        run->u.debugstatus = progress;
                        run->linebyline(run_next, true, false);
                    }

                    AuxScope* up = run->dad;
                    if (!(up && up->son.get() == run)) {
                        *ctx = reinterpret_cast<auxContext*>(run);
                        return auxDebugAction::AUX_DEBUG_CONTINUE;
                    }
                    up->FinalizeChildUDFCall();
                    up->CompletePendingAssignmentAfterDebugResume();
                    run = up;
                }
                *ctx = reinterpret_cast<auxContext*>(parent);
                return auxDebugAction::AUX_DEBUG_CONTINUE;
            }
            *ctx = reinterpret_cast<auxContext*>(parent);
        }
        return auxDebugAction::AUX_DEBUG_CONTINUE;
    }
    catch (AuxScope* ast) {
        if (ast->u.debugstatus == paused) {
            // hit another breakpoint or step pause
            *ctx = reinterpret_cast<auxContext*>(ast);
            return auxDebugAction::AUX_DEBUG_NO_DEBUG;
        }
        if (ast->u.debugstatus == abort2base) {
            AuxScope* base = ast;
            while (base->dad) base = base->dad;
            base->son.reset();
            *ctx = reinterpret_cast<auxContext*>(base);
            return auxDebugAction::AUX_DEBUG_ABORT_BASE;
        }
        *ctx = reinterpret_cast<auxContext*>(ast);
        return auxDebugAction::AUX_DEBUG_ABORT_BASE;
    }
    catch (const AuxScope_exception& e) {
        return abort_to_base_with_error(frame, e.getErrMsg());
    }
    catch (const char* msg) {
        return abort_to_base_with_error(frame, msg ? msg : "Unknown engine error during debug resume.");
    }
    catch (const std::exception& e) {
        return abort_to_base_with_error(frame, e.what() ? e.what() : "std::exception during debug resume.");
    }
    catch (...) {
        return abort_to_base_with_error(frame, "Unknown engine error during debug resume.");
    }
}

const char* aux_get_status_message(auxContext* ctx)
{
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame || !frame->pEnv) {
        return nullptr;
    }
    return frame->statusMsg.empty() ? nullptr : frame->statusMsg.c_str();
}

std::shared_ptr<const auxProgressiveAudio> aux_progressive_audio(AuxObj obj)
{
    return obj ? asCVar(obj)->progressive : nullptr;
}

int aux_poll_async(auxContext* ctx)
{
    bool filterUpdatesOnly;
    return aux_poll_async(ctx, filterUpdatesOnly);
}

int aux_poll_async(auxContext* ctx, bool& filterUpdatesOnly)
{
    filterUpdatesOnly = true;
    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!ctx || !frame->pEnv) {
        return 0;
    }
    return frame->drain_async_jobs(filterUpdatesOnly);
}

int aux_debug_get_pause_info(auxContext* ctx, auxDebugInfo& out)
{
    if (!ctx) return -1;

    AuxScope* frame = reinterpret_cast<AuxScope*>(ctx);
    if (!frame || !frame->pEnv) return -1;

    // Not paused ? nothing to report
    if (frame->u.debugstatus != paused || frame->u.paused_node == nullptr)
        return -1;

    static thread_local auxContext* paused_frame = nullptr;
    paused_frame = reinterpret_cast<auxContext*>(frame);
    out.ctx = &paused_frame;

    // UDF name
    out.filename = frame->u.paused_file.c_str();

    // Line number
    out.line = frame->u.paused_line;

    return 0;
}
