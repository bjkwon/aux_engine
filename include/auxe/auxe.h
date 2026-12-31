#pragma once

// Public auxe (AUX Engine) API.
// NOTE: This is a C++ API (uses std::string / std::vector / std::map).

#include <string>
#include <vector>
#include <map>
#include <memory>
#include <complex>
#include <cstddef>
#include <cstdint>

using std::string;
using std::vector;
using std::map;
using std::complex;

// ---- DLL export/import (Windows) ----
#if defined(_WIN32) || defined(__CYGWIN__)
  #if defined(AUXE_BUILD_DLL)
    #define AUXE_API __declspec(dllexport)
  #else
    #define AUXE_API __declspec(dllimport)
  #endif
#else
  #define AUXE_API
#endif

typedef struct auxContext auxContext;
// AuxObj is opaque, but actually a pointer type
struct _AuxObj;
using AuxObj = const _AuxObj*;

// Retained first-channel frames. The prefix [0, ready()) is immutable and safe to
// read on an audio thread for the lifetime of the shared reference.
struct auxProgressiveAudio {
    virtual ~auxProgressiveAudio() = default;
    virtual size_t ready() const = 0;
    virtual bool finished() const = 0;
    virtual bool canceled() const = 0;
    virtual const double* samples() const = 0;
    size_t totalFrames = 0;
    size_t rowFrames = 0;
    int sampleRate = 0;
    double startMs = 0;
};
AUXE_API std::shared_ptr<const auxProgressiveAudio> aux_progressive_audio(AuxObj object);

// The right channel shares the same published prefix and lifetime. Null for mono.
AUXE_API const double* aux_progressive_right_samples(const auxProgressiveAudio& source);

static constexpr uint32_t AUXE_NATIVE_MODULE_ABI_VERSION = 1;

enum class auxDebugAction {
    AUX_DEBUG_NO_DEBUG = -1,
    AUX_DEBUG_CONTINUE = 0,
    AUX_DEBUG_STEP,
    AUX_DEBUG_STEP_OUT,
    AUX_DEBUG_STEP_IN,
    AUX_DEBUG_ABORT_BASE
};

enum class auxEvalStatus {
    AUX_EVAL_OK = 0,
    AUX_EVAL_ERROR = 1,
    AUX_EVAL_PAUSED = 2
};

enum class auxGraphicsEventKind {
    AUX_GRAPHICS_OBJECT_CREATED = 0,
    AUX_GRAPHICS_OBJECT_DELETED,
    AUX_GRAPHICS_PROPERTY_CHANGED,
    AUX_GRAPHICS_CURRENT_FIGURE_CHANGED,
    AUX_GRAPHICS_CURRENT_AXES_CHANGED,
    AUX_GRAPHICS_NAMED_PLOT_SOURCE_UPDATED
};

enum class auxPlaybackCommand {
    AUX_PLAYBACK_STOP = 0,
    AUX_PLAYBACK_PAUSE,
    AUX_PLAYBACK_RESUME
};

enum class auxRecordCommand {
    AUX_RECORD_STOP = 0,
    AUX_RECORD_PAUSE,
    AUX_RECORD_RESUME
};

struct auxDebugInfo {
    auxContext** ctx;   // current context / frame
    string filename;
    int line;          // current line number in UDF (or -1 if unknown)
};

using auxDebugHook = auxDebugAction(*)(const auxDebugInfo&);
using auxGraphicsNotifyHook = int(*)(void* userdata, const struct auxGraphicsEvent& event, string& errstr);
using auxGraphicsCurrentHandleHook = uint64_t(*)(void* userdata);
using auxGraphicsCreateFigureHook = uint64_t(*)(void* userdata, string& errstr);
using auxGraphicsFigureFromHandleHook = uint64_t(*)(void* userdata, uint64_t handle_id, string& errstr);
using auxGraphicsFigureAtPosHook = uint64_t(*)(void* userdata, const double pos[4], string& errstr);
using auxGraphicsNamedFigureHook = uint64_t(*)(void* userdata, const char* source_name, string& errstr);
using auxGraphicsPlotHook = uint64_t(*)(void* userdata, uint64_t target_handle_id, AuxObj object, const char* source_expr, const char* style_text, string& errstr);
using auxGraphicsLineHook = uint64_t(*)(void* userdata, uint64_t target_handle_id, AuxObj x_object, AuxObj y_object, string& errstr);
using auxGraphicsCreateAxesHook = uint64_t(*)(void* userdata, string& errstr);
using auxGraphicsAxesFromHandleHook = uint64_t(*)(void* userdata, uint64_t handle_id, string& errstr);
using auxGraphicsAxesAtPosHook = uint64_t(*)(void* userdata, const double pos[4], string& errstr);
using auxGraphicsDeleteHandleHook = int(*)(void* userdata, uint64_t handle_id, string& errstr);
using auxGraphicsRepaintHandleHook = int(*)(void* userdata, uint64_t handle_id, string& errstr);
using auxPlaybackStartHook = int(*)(void* userdata, uint64_t handle_id, AuxObj object, int repeat_count, int reuse_existing_handle, string& errstr);
using auxPlaybackControlHook = int(*)(void* userdata, uint64_t handle_id, auxPlaybackCommand command, string& errstr);
struct auxRecordResult {
    int sample_rate = 0;
    int num_channels = 0;
    vector<double> interleaved;
};
using auxRecordHook = int(*)(void* userdata, int device_id, int sample_rate, int num_channels, double duration_ms, auxRecordResult& result, string& errstr);
struct auxAsyncRecordSpec {
    int device_id = 0;
    int sample_rate = 0;
    int num_channels = 1;
    double duration_ms = -1.0;
    double block_ms = 100.0;
    string callback_name;
};
struct auxRecordCallbackPayload {
    int sample_rate = 0;
    int num_channels = 1;
    int callback_index = 0;
    vector<double> interleaved;
};
using auxAsyncRecordStartHook = int(*)(void* userdata, uint64_t handle_id, const auxAsyncRecordSpec& spec, string& errstr);
using auxAsyncRecordControlHook = int(*)(void* userdata, uint64_t handle_id, auxRecordCommand command, string& errstr);

typedef double auxtype;

struct auxGraphicsEvent {
    auxGraphicsEventKind kind = auxGraphicsEventKind::AUX_GRAPHICS_OBJECT_CREATED;
    AuxObj object = nullptr;
    string property_name;
};

struct auxGraphicsBackend {
    void* userdata = nullptr;
    auxGraphicsNotifyHook notify = nullptr;
    auxGraphicsCurrentHandleHook current_figure = nullptr;
    auxGraphicsCurrentHandleHook current_axes = nullptr;
    auxGraphicsCreateFigureHook create_figure = nullptr;
    auxGraphicsFigureFromHandleHook figure_from_handle = nullptr;
    auxGraphicsFigureAtPosHook figure_at_pos = nullptr;
    auxGraphicsNamedFigureHook named_figure = nullptr;
    auxGraphicsPlotHook plot = nullptr;
    auxGraphicsLineHook line = nullptr;
    auxGraphicsCreateAxesHook create_axes = nullptr;
    auxGraphicsAxesFromHandleHook axes_from_handle = nullptr;
    auxGraphicsAxesAtPosHook axes_at_pos = nullptr;
    auxGraphicsDeleteHandleHook delete_handle = nullptr;
    auxGraphicsRepaintHandleHook repaint_handle = nullptr;
};

struct auxPlaybackBackend {
    void* userdata = nullptr;
    auxPlaybackStartHook start = nullptr;
    auxPlaybackControlHook control = nullptr;
    auxRecordHook record = nullptr;
    auxAsyncRecordStartHook record_async_start = nullptr;
    auxAsyncRecordControlHook record_async_control = nullptr;
};

struct auxStruct {
    const void* data;         // pointer to interleaved samples
    size_t         numFrames;    // number of frames (per channel)
    int            numChannels;  // 1 = mono, 2 = stereo, ...
    double         sampleRate;   // e.g. 8000.0
};

struct AuxSignal {
    uint64_t nSamples;
    uint64_t nGroups;
    union
    {
        auxtype* buf;
        complex<auxtype>* cbuf;
        char* strbuf;
        bool* logbuf;
    };
    char bufType;
    int fs;
    double tmark;
};

struct auxNativeValue {
    const void* impl = nullptr;
};

struct auxNativeMutableValue {
    void* impl = nullptr;
};

using auxNativeFunctionCallback = int(*)(auxContext* ctx,
                                         auxNativeValue receiver,
                                         const auxNativeValue* args,
                                         size_t nargs,
                                         auxNativeMutableValue result,
                                         char* err,
                                         size_t err_cap);

struct auxNativeFunctionDesc {
    const char* name = nullptr;
    int min_args = 0;
    int max_args = 0;
    int allow_dot_call = 0;
    auxNativeFunctionCallback callback = nullptr;
};

struct auxNativeModuleInfo {
    uint32_t abi_version = AUXE_NATIVE_MODULE_ABI_VERSION;
    const char* name = nullptr;
    const auxNativeFunctionDesc* functions = nullptr;
    size_t function_count = 0;
};

struct auxNativeModuleHost {
    uint32_t abi_version = AUXE_NATIVE_MODULE_ABI_VERSION;
    size_t size = sizeof(auxNativeModuleHost);

    uint16_t (*value_type)(auxNativeValue value) = nullptr;
    int (*value_get_scalar)(auxNativeValue value, auxtype* out) = nullptr;
    size_t (*value_vector_length)(auxNativeValue value) = nullptr;
    size_t (*value_copy_vector)(auxNativeValue value, auxtype* out, size_t max_len) = nullptr;
    size_t (*value_string_length)(auxNativeValue value) = nullptr;
    size_t (*value_copy_string)(auxNativeValue value, char* out, size_t max_len) = nullptr;
    int (*value_num_channels)(auxNativeValue value) = nullptr;
    size_t (*value_flatten_channel_length)(auxNativeValue value, int channel_index) = nullptr;
    size_t (*value_flatten_channel)(auxNativeValue value, int channel_index, auxtype* out, size_t max_len) = nullptr;

    int (*result_set_null)(auxNativeMutableValue result) = nullptr;
    int (*result_set_scalar)(auxNativeMutableValue result, auxtype value) = nullptr;
    int (*result_set_vector)(auxNativeMutableValue result, const auxtype* values, size_t len) = nullptr;
    int (*result_set_string)(auxNativeMutableValue result, const char* value) = nullptr;
    int (*result_set_audio_mono)(auxNativeMutableValue result, const auxtype* values, size_t frames, int sample_rate) = nullptr;
    int (*result_set_audio_stereo)(auxNativeMutableValue result, const auxtype* left, const auxtype* right, size_t frames, int sample_rate) = nullptr;
    int (*value_sample_rate)(auxNativeValue value) = nullptr;
    int (*result_set_bytes)(auxNativeMutableValue result, const unsigned char* values, size_t len) = nullptr;
    int (*result_set_file)(auxNativeMutableValue result, const char* path, int preferred_sample_rate) = nullptr;
};

using auxNativeModuleInit = int(*)(const auxNativeModuleHost* host,
                                  auxNativeModuleInfo* info,
                                  char* err,
                                  size_t err_cap);

typedef struct {
    int sample_rate;
    int display_precision;
    int display_limit_x;
    int display_limit_y;
    int display_limit_bytes;
    int display_limit_str;
    vector<string> search_paths;
    auxDebugHook debug_hook;
} auxConfig;

AUXE_API string aux_version(auxContext* ctx);

AUXE_API auxContext* aux_init(auxConfig* cfg);
AUXE_API void        aux_close(auxContext* ctx);

AUXE_API int         aux_eval(auxContext** ctx, const string& script, const auxConfig& cfg, string& preview); // returns 0 for success, preview shows the outcome; returns 1 for error preview shows the error
AUXE_API int         aux_del_var(auxContext* ctx, const string& varname);
AUXE_API uint16_t    aux_type(const AuxObj& v);
AUXE_API bool        aux_is_audio(const AuxObj& v);
AUXE_API size_t      aux_vector_length(const AuxObj& v);
AUXE_API size_t      aux_copy_vector(const AuxObj& v, auxtype* out, size_t max_len);
AUXE_API int         aux_num_channels(const AuxObj& v);
AUXE_API int         aux_num_segments(const AuxObj& v, int channel_index);
AUXE_API bool        aux_get_segment(const AuxObj& v, int channel_index, int segment_index, AuxSignal& out);
AUXE_API size_t      aux_flatten_channel_length(const AuxObj& v, int channel_index);
AUXE_API size_t      aux_flatten_channel(const AuxObj& v, int channel_index, auxtype* out, size_t max_len);
AUXE_API bool        aux_fft_power_db(const AuxObj& v, int channel_index, int start_timeline_sample, int num_timeline_samples, int offset_samples, vector<double>& out_db);
// Same as above but only floored at floor_db (no -80..0 dB clamp), for callers that rescale the result.
AUXE_API bool        aux_fft_power_db(const AuxObj& v, int channel_index, int start_timeline_sample, int num_timeline_samples, int offset_samples, vector<double>& out_db, double floor_db);
AUXE_API int         aux_get_vars(auxContext* ctx, vector<string>& vars);
AUXE_API AuxObj      aux_get_var(auxContext* ctx, const string& varname);
AUXE_API int         aux_set_handle_values(auxContext* ctx, const string& varname, const vector<uint64_t>& ids);
AUXE_API vector<AuxObj> aux_get_cell(auxContext* ctx, const string& varname);
AUXE_API map<string, AuxObj> aux_get_struct(auxContext* ctx, const string& varname);
// Returns a borrowed member; valid only while the containing object remains unchanged.
AUXE_API AuxObj aux_get_struct_member(AuxObj object, const string& name);
AUXE_API int        aux_describe_var(auxContext* ctx, const AuxObj& v, const auxConfig& cfg, uint16_t& type, string& size, string& preview);
AUXE_API int         aux_preview_current(auxContext* ctx, const auxConfig& cfg, string& preview);

AUXE_API int         aux_debug_add_breakpoints(auxContext* ctx, const string& udfpath, const vector<int>& lines);
AUXE_API int         aux_debug_del_breakpoints(auxContext* ctx, const string& udfpath, const vector<int>& lines);
AUXE_API vector<int> aux_debug_view_breakpoints(auxContext* ctx, const string& udfpath, vector<int>& lines);

AUXE_API int         aux_define_udf(auxContext* ctx, const string& udfname, const string& udfpath, string& errstr);

AUXE_API int aux_get_fs(auxContext* ctx);
AUXE_API int aux_set_fs(auxContext* ctx, int fs);

AUXE_API string aux_get_udfpath(auxContext* ctx);
AUXE_API int aux_remove_udfpath(auxContext* ctx, const string& udfpath);
AUXE_API int aux_add_udfpath(auxContext* ctx, const string& udfpath);

AUXE_API vector<string> aux_enum_vars(auxContext* ctx);
AUXE_API auxDebugAction aux_handle_debug_key(auxContext* ctx, const string& instr);

AUXE_API int aux_register_udf(auxContext* ctx, const string& udfname);
// Cached standalone UDFs: lower-case name -> file path recorded when the UDF was read.
// The path is relative (e.g. "foo.aux") when the file was found in the current working
// directory. Class method entries are not included.
AUXE_API map<string, string> aux_list_udfs(auxContext* ctx);
// Drop a cached standalone UDF so the next call searches for its file again (useful after the
// working directory changes). Must not be called while the UDF is executing or paused in the
// debugger. Returns 0 if removed, 1 if not cached, -1 on invalid context.
AUXE_API int aux_forget_udf(auxContext* ctx, const string& udfname);
AUXE_API auxDebugAction aux_debug_resume(auxContext** ctx, auxDebugAction act);
AUXE_API const char* aux_get_status_message(auxContext* ctx);
// filterUpdatesOnly permits a host to retain cached top-level audio prefixes.
// Poll on the evaluator thread to publish <- results and advance progblocks.
// Filter handle members, including h.block, can still change at the same size.
AUXE_API int aux_poll_async(auxContext* ctx, bool& filterUpdatesOnly);
AUXE_API int aux_poll_async(auxContext* ctx); // returns number of async assignments and progressive results updated

AUXE_API int aux_install_graphics_backend(auxContext* ctx, const auxGraphicsBackend& backend);
AUXE_API int aux_clear_graphics_backend(auxContext* ctx);
AUXE_API bool aux_has_graphics_backend(auxContext* ctx);
AUXE_API int aux_graphics_notify(auxContext* ctx, const auxGraphicsEvent& event, string& errstr);

AUXE_API int aux_install_playback_backend(auxContext* ctx, const auxPlaybackBackend& backend);
using auxStreamStartHook = int(*)(void* userdata, uint64_t handle_id, const string& path_or_url, string& errstr);
AUXE_API int aux_install_playback_backend(auxContext* ctx, const auxPlaybackBackend& backend, auxStreamStartHook stream_start);
struct auxPlaybackCallbackState;
struct auxPlaybackCallbackSpec {
    int interval_ms;
    string name;
    std::shared_ptr<auxPlaybackCallbackState> state;
};
AUXE_API std::shared_ptr<auxPlaybackCallbackState> aux_create_playback_callback(AuxObj user = nullptr);
using auxPlaybackCallbackStartHook = int(*)(void*, uint64_t, AuxObj, const auxPlaybackCallbackSpec&, string& error);
AUXE_API int aux_install_playback_backend(auxContext*, const auxPlaybackBackend&, auxStreamStartHook, auxPlaybackCallbackStartHook);
// Optional output selection for new sessions. ID 0 denotes the default output.
// Reusing a handle goes through the original start hook on the existing session.
using auxPlaybackDeviceStartHook = int(*)(void* userdata, uint64_t handle_id, AuxObj object,
                                        int repeat_count, int device_id, string& errstr);
AUXE_API int aux_install_playback_backend(auxContext*, const auxPlaybackBackend&, auxStreamStartHook,
                                          auxPlaybackCallbackStartHook, auxPlaybackDeviceStartHook);
struct auxPlaybackCallbackPayload : auxRecordCallbackPayload {
    int position = 0; // processed frames, exclusive
    int total = 0;
    bool done = false;
};
// Keep one state per session. Graphics objects are borrowed until the next invocation.
AUXE_API int aux_invoke_playback_callback(auxContext* ctx, uint64_t id, const auxPlaybackCallbackSpec& spec,
    const auxPlaybackCallbackPayload& payload,
    map<uint64_t, AuxObj>& graphics, string& error);
AUXE_API int aux_clear_playback_backend(auxContext* ctx);
AUXE_API bool aux_has_playback_backend(auxContext* ctx);
AUXE_API int aux_update_runtime_handle_members(auxContext* ctx, uint64_t handle_id, const map<string, double>& members);
AUXE_API int aux_invoke_record_callback(auxContext** ctx, uint64_t session_id, const string& callback_name, const auxRecordCallbackPayload& payload, const auxConfig& cfg, string& preview_or_error);
AUXE_API int aux_attach_record_callback_outputs_to_handle(auxContext* ctx, uint64_t session_id, uint64_t handle_id);

// Optional: query where we are paused
AUXE_API int aux_debug_get_pause_info(auxContext* ctx, auxDebugInfo& out);
