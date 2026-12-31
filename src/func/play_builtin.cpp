#include "functions_common.h"

#include <atomic>
#include <limits>

namespace {

Cfunction make_play_builtin(fGate fp)
{
	Cfunction ft;
	ft.func = fp;
	ft.alwaysstatic = false;
	ft.desc_arg_req = { "audio_or_handle_or_device_id" };
	ft.desc_arg_opt = { "audio_or_repeat", "repeat_or_callback", "user" };
	ft.defaultarg = { CVar(1.), CVar(1.), CVar() };
	for (int i = 0; i < 4; ++i)
		ft.allowed_arg_types.push_back({ 0xFFFF });
	ft.narg1 = 1;
	ft.narg2 = 4;
	return ft;
}

bool is_playback_handle(const CVar& value)
{
	return value.IsRuntimeHandle() &&
		value.strut.find("fs") != value.strut.end() &&
		value.strut.find("dur") != value.strut.end() &&
		value.strut.find("repeat_left") != value.strut.end() &&
		value.strut.find("prog") != value.strut.end();
}

bool is_recording_handle(const CVar& value)
{
	if (!value.IsRuntimeHandle())
		return false;
	const auto typeIt = value.strut.find("type");
	if (typeIt == value.strut.end() || !typeIt->second.IsString())
		return false;
	return typeIt->second.str() == "audio_record";
}

bool is_audio_value(const CVar& value)
{
	const auto tp = value.type();
	return ISAUDIO(tp) || ISAUDIOG(tp);
}

const AstNode* first_arg_node(const AstNode* pnode)
{
	if (!pnode) return nullptr;
	return get_first_arg(pnode, pnode->type == N_STRUCT);
}

int parse_repeat_count(const CVar& value)
{
	if (!ISSCALARG(value.type()))
		return -1;
	const double rounded = std::round(value.value());
	if (!std::isfinite(rounded) || rounded > std::numeric_limits<int>::max() || rounded < 1.0 || std::fabs(value.value() - rounded) > 1e-9)
		return -1;
	return static_cast<int>(rounded);
}

double audio_duration_ms(const CVar& audio)
{
	return audio.alldur();
}

int audio_sample_rate(const CVar& audio)
{
	if (audio.GetFs() > 0)
		return audio.GetFs();
	if (audio.next && audio.next->GetFs() > 0)
		return audio.next->GetFs();
	return 1;
}

void set_playback_member(CVar& target, const char* name, double value)
{
	CVar member;
	member.SetValue(static_cast<auxtype>(value));
	target.strut[name] = member;
}

void set_recording_member(CVar& target, const char* name, double value)
{
	set_playback_member(target, name, value);
}

void set_playback_handle_result(CVar& out, uint64_t handle_id, int fs, double duration_ms, int repeat_count)
{
	out.Reset(1);
	out.SetValue(static_cast<auxtype>(handle_id));
	out.MarkHandle(true);
	set_playback_member(out, "fs", fs);
	set_playback_member(out, "dur", duration_ms);
	set_playback_member(out, "repeat_left", std::max(0, repeat_count - 1));
	set_playback_member(out, "prog", 0.0);
    set_playback_member(out, "active", 1);
    set_playback_member(out, "paused", 0);
    set_playback_member(out, "underflow_count", 0);
    set_playback_member(out, "underflow_duration", 0);
}

uint64_t next_playback_handle_id()
{
	static std::atomic<uint64_t> next_id{100000};
	return next_id.fetch_add(1, std::memory_order_relaxed);
}

struct PlayCall
{
	const CVar* handle_arg = nullptr;
	const CVar* audio_arg = nullptr;
	int repeat_count = 1;
};

bool try_parse_play_call(const vector<const CVar*>& actuals, PlayCall& out)
{
	if (actuals.empty() || actuals.size() > 3)
		return false;

	out = PlayCall{};
	if (actuals.size() == 1) {
		if (!actuals[0] || !is_audio_value(*actuals[0]))
			return false;
		out.audio_arg = actuals[0];
		return true;
	}

	if (actuals.size() == 2) {
		if (actuals[0] && is_playback_handle(*actuals[0])) {
			if (!actuals[1] || !is_audio_value(*actuals[1]))
				return false;
			out.handle_arg = actuals[0];
			out.audio_arg = actuals[1];
			return true;
		}
		if (!actuals[0] || !is_audio_value(*actuals[0]))
			return false;
		const int repeat = parse_repeat_count(*actuals[1]);
		if (repeat < 1)
			return false;
		out.audio_arg = actuals[0];
		out.repeat_count = repeat;
		return true;
	}

	if (!actuals[0] || !is_playback_handle(*actuals[0]) || !actuals[1] || !is_audio_value(*actuals[1]))
		return false;
	const int repeat = parse_repeat_count(*actuals[2]);
	if (repeat < 1)
		return false;
	out.handle_arg = actuals[0];
	out.audio_arg = actuals[1];
	out.repeat_count = repeat;
	return true;
}

} // namespace

Cfunction set_builtin_function_streamplay(fGate fp)
{
    Cfunction ft;
    ft.func = fp;
    ft.alwaysstatic = true;
    ft.desc_arg_req = { "path_or_url" };
    ft.allowed_arg_types.push_back({ TYPEBIT_STRING + 1, TYPEBIT_STRING + 2 });
    ft.narg1 = ft.narg2 = 1;
    return ft;
}

void _streamplay(AuxScope* past, const AstNode* call, const vector<CVar>&)
{
    const auto start = past->pEnv->stream_start;
    if (!start)
        throw exception_etc(*past, call, "Streaming playback is unavailable in this frontend.").raise();
    const auto source = past->Sig.str();
    if (source.empty())
        throw exception_etc(*past, call, "streamplay() requires a file path or HTTP(S) URL.").raise();
    const auto id = next_playback_handle_id();
    string err;
    if (!start(past->pEnv->playback_backend.userdata, id, source, err))
        throw exception_etc(*past, call, err.empty() ? "Could not start streaming playback." : err).raise();
    set_playback_handle_result(past->Sig, id, 0, 0, 1);
    set_playback_member(past->Sig, "durLeft", 0);
}

Cfunction set_builtin_function_play(fGate fp)
{
	return make_play_builtin(fp);
}

Cfunction set_builtin_function_stop_pause_resume(fGate fp)
{
	Cfunction ft;
	ft.func = fp;
	ft.alwaysstatic = false;
	ft.desc_arg_req = { "handle" };
	ft.narg1 = 1;
	ft.narg2 = 1;
	ft.allowed_arg_types.push_back({ 0xFFFF });
	return ft;
}

static void start_playback(AuxScope* past, const AstNode* call, const CVar& audio,
                           uint64_t handle_id, int repeat, bool reuse, int device_id = -1)
{
	if (!past->pEnv->playback_backend.start)
		throw exception_etc(*past, call, "Audio playback backend not available in this frontend.").raise();
	set_playback_handle_result(past->Sig, handle_id, audio_sample_rate(audio), audio_duration_ms(audio), repeat);
    if (audio.progressive) {
        set_playback_member(past->Sig, "source_underflow_count", 0);
        set_playback_member(past->Sig, "underflow_blocks", 0);
        set_playback_member(past->Sig, "blocks_requested", 0);
        set_playback_member(past->Sig, "dur", audio.progressive->startMs +
            1000.0 * repeat * audio.progressive->totalFrames / audio.progressive->sampleRate);
    }

	string err;
	const auto& backend = past->pEnv->playback_backend;
	const auto object = reinterpret_cast<AuxObj>(&audio);
	const auto device_start = past->pEnv->device_start;
	const int ok = device_id >= 0 && device_start
		? device_start(backend.userdata, handle_id, object, repeat, device_id, err)
		: backend.start(backend.userdata, handle_id, object, repeat, reuse, err);
	if (!ok && device_id >= 0)
		throw exception_etc(*past, call, err.empty() ? "Could not start playback on requested output." : err).raise();
	if (ok == 0) {
		past->Sig.Reset(1);
		past->Sig.SetValue(-1.);
		return;
	}
}

void start_single_playback(AuxScope* past, const AstNode* call, const CVar& audio)
{
	start_playback(past, call, audio, next_playback_handle_id(), 1, false);
}

void _play(AuxScope* past, const AstNode* pnode, const vector<CVar>& args)
{
	if (!past || !past->pEnv || !past->pEnv->playback_backend.start)
		throw exception_etc(*past, pnode, "Audio playback backend not available in this frontend.").raise();

	PlayCall parsed;
	bool parsed_ok = false;

	if (pnode && pnode->type == N_STRUCT) {
		if (is_playback_handle(past->Sig)) {
			if (!args.empty() && is_audio_value(args[0])) {
				parsed.handle_arg = &past->Sig;
				parsed.audio_arg = &args[0];
				parsed.repeat_count = 1;
				if (args.size() > 1) {
					const int repeat = parse_repeat_count(args[1]);
					if (repeat >= 1)
						parsed.repeat_count = repeat;
				}
				parsed_ok = true;
			}
		}
		else if (is_audio_value(past->Sig)) {
			parsed.audio_arg = &past->Sig;
			parsed.repeat_count = 1;
			if (!args.empty()) {
				const int repeat = parse_repeat_count(args[0]);
				if (repeat >= 1)
					parsed.repeat_count = repeat;
			}
			parsed_ok = true;
		}
	}

	int actualCount = 0;
	for (const AstNode* an = first_arg_node(pnode); an; an = an->next)
		++actualCount;
	if ((actualCount == 0 && !parsed_ok) || actualCount > 4)
		throw exception_etc(*past, pnode, "play() requires an audio object.").raise();

	// Only function calls accept a leading device ID. Handles also carry a
	// numeric value, so require a plain real scalar and audio in position two.
	if (pnode && pnode->type != N_STRUCT && (actualCount == 2 || actualCount == 3) &&
		!is_playback_handle(past->Sig) && args.size() >= static_cast<size_t>(actualCount - 1) &&
		is_audio_value(args[0])) {
		if (past->Sig.type() != TYPEBIT_REAL + 1)
			throw exception_etc(*past, pnode, "Output device ID must be a real scalar.").raise();
		const double id = past->Sig.value();
		if (!(id >= 0 && id <= std::numeric_limits<int>::max()) || std::floor(id) != id)
			throw exception_etc(*past, pnode, "Output device ID must be a nonnegative integer.").raise();
		if (id > 0 && !past->pEnv->device_start)
			throw exception_etc(*past, pnode, "Output device selection is unavailable in this frontend.").raise();
		const int repeat = actualCount == 3 ? parse_repeat_count(args[1]) : 1;
		if (repeat < 1 || (actualCount == 3 && args[1].type() != TYPEBIT_REAL + 1))
			throw exception_etc(*past, pnode, "repeat must be a positive integer.").raise();
		const CVar audio = args[0];
		start_playback(past, pnode, audio, next_playback_handle_id(), repeat, false, static_cast<int>(id));
		return;
	}

	// The third argument is numeric in the existing play(handle,audio,repeat) form.
	if (actualCount >= 3 && is_audio_value(past->Sig) && args.size() >= static_cast<size_t>(actualCount - 1) && args[1].IsString()) {
		const auto start = past->pEnv->callback_start;
		if (!start || past->Sig.progressive)
			throw exception_etc(*past, pnode, "Playback callbacks require a supported backend and buffered audio.").raise();
		const string name = args[1].str();
		if (!ISSCALARG(args[0].type()) || !(args[0].value() >= 1 && args[0].value() <= 2147483647) ||
		    std::floor(args[0].value()) != args[0].value())
			throw exception_etc(*past, pnode, "Callback interval must be a positive integer in ms.").raise();
		string error;
		if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_") != string::npos ||
		    !past->ReadUDF(error, name))
			throw exception_etc(*past, pnode, error.empty() ? "Playback callback UDF not found: " + name : error).raise();
		const CVar audio = past->Sig;
		const auto id = next_playback_handle_id();
		const AuxObj user = actualCount == 4 ? reinterpret_cast<AuxObj>(&args[2]) : nullptr;
		const auxPlaybackCallbackSpec spec{static_cast<int>(args[0].value()), name, aux_create_playback_callback(user)};
		if (!start(past->pEnv->playback_backend.userdata, id, reinterpret_cast<AuxObj>(&audio), spec, error))
			throw exception_etc(*past, pnode, error.empty() ? "Playback callback start failed." : error).raise();
		set_playback_handle_result(past->Sig, id, audio_sample_rate(audio), audio_duration_ms(audio), 1);
		return;
	}

	if (actualCount > 3)
		throw exception_etc(*past, pnode, "Expected play(audio, interval_ms, callback_name, user).").raise();

	if (!parsed_ok) {
		vector<const CVar*> receiverFirst;
		receiverFirst.reserve(static_cast<size_t>(actualCount));
		receiverFirst.push_back(&past->Sig);
		for (int i = 1; i < actualCount && i - 1 < static_cast<int>(args.size()); ++i)
			receiverFirst.push_back(&args[static_cast<size_t>(i - 1)]);
		if (receiverFirst.size() == static_cast<size_t>(actualCount))
			parsed_ok = try_parse_play_call(receiverFirst, parsed);
	}

	if (!parsed_ok) {
		vector<const CVar*> argsOnly;
		argsOnly.reserve(static_cast<size_t>(actualCount));
		for (int i = 0; i < actualCount && i < static_cast<int>(args.size()); ++i)
			argsOnly.push_back(&args[static_cast<size_t>(i)]);
		if (argsOnly.size() == static_cast<size_t>(actualCount))
			parsed_ok = try_parse_play_call(argsOnly, parsed);
	}

	if (!parsed_ok) {
		const bool receiverLooksLikeHandle = is_playback_handle(past->Sig);
		const bool argsLookLikeHandle = !args.empty() && is_playback_handle(args[0]);
		if ((receiverLooksLikeHandle || argsLookLikeHandle) && actualCount >= 2)
			throw exception_etc(*past, pnode, "play(handle, x, repeat) requires an active playback handle.").raise();
		if ((actualCount == 2 || actualCount == 3) && !args.empty()) {
			const CVar& maybeRepeat = args[std::min<int>(static_cast<int>(args.size()) - 1, actualCount - 2)];
			if (parse_repeat_count(maybeRepeat) < 1)
				throw exception_etc(*past, pnode, "repeat must be a positive integer.").raise();
		}
		throw exception_etc(*past, pnode, "play() requires an audio object.").raise();
	}

	const CVar audio_copy = *parsed.audio_arg;

	const uint64_t handle_id = parsed.handle_arg
		? static_cast<uint64_t>(std::llround(parsed.handle_arg->value()))
		: next_playback_handle_id();
	start_playback(past, pnode, audio_copy, handle_id, parsed.repeat_count, parsed.handle_arg != nullptr);
}

void _stop_pause_resume(AuxScope* past, const AstNode* pnode, const vector<CVar>& args)
{
    if (past && pnode && !strcmp(pnode->str, "stop") && past->cancel_progressive(past->Sig))
        return;

	if (!past || !past->pEnv || !past->pEnv->playback_backend.control)
		throw exception_etc(*past, pnode, "Audio playback control backend not available in this frontend.").raise();

	const char* fname = (pnode && pnode->str) ? pnode->str : "";
	auxPlaybackCommand command = auxPlaybackCommand::AUX_PLAYBACK_STOP;
	auxRecordCommand record_command = auxRecordCommand::AUX_RECORD_STOP;
	if (strcmp(fname, "stop") == 0) {
		command = auxPlaybackCommand::AUX_PLAYBACK_STOP;
		record_command = auxRecordCommand::AUX_RECORD_STOP;
	}
	else if (strcmp(fname, "pause") == 0) {
		command = auxPlaybackCommand::AUX_PLAYBACK_PAUSE;
		record_command = auxRecordCommand::AUX_RECORD_PAUSE;
	}
	else if (strcmp(fname, "resume") == 0) {
		command = auxPlaybackCommand::AUX_PLAYBACK_RESUME;
		record_command = auxRecordCommand::AUX_RECORD_RESUME;
	}
	else {
		throw exception_etc(*past, pnode, string(fname) + "() is not available yet.").raise();
	}

	const CVar* handle_arg = nullptr;
	if (is_playback_handle(past->Sig) || is_recording_handle(past->Sig)) {
		handle_arg = &past->Sig;
	}
	else if (!args.empty() && (is_playback_handle(args[0]) || is_recording_handle(args[0]))) {
		handle_arg = &args[0];
	}

	if (!handle_arg || !ISSCALARG(handle_arg->type()))
		throw exception_etc(*past, pnode, string(fname) + "() requires an audio handle.").raise();

	const double handleValue = handle_arg->value();
	const double rounded = std::round(handleValue);
	if (rounded <= 0 || std::fabs(handleValue - rounded) > 1e-9)
		throw exception_etc(*past, pnode, string(fname) + "() requires an audio handle.").raise();

	const bool recording_handle = is_recording_handle(*handle_arg);
	if (recording_handle) {
		if (!past->pEnv->playback_backend.record_async_control)
			throw exception_etc(*past, pnode, "Audio recording control backend not available in this frontend.").raise();

		string err;
		const int ok = past->pEnv->playback_backend.record_async_control(
			past->pEnv->playback_backend.userdata,
			static_cast<uint64_t>(rounded),
			record_command,
			err);
		if (ok != 0) {
			past->Sig = *handle_arg;
			if (record_command == auxRecordCommand::AUX_RECORD_STOP) {
				set_recording_member(past->Sig, "active", 0.0);
				set_recording_member(past->Sig, "paused", 0.0);
				if (past->Sig.strut.find("dur") != past->Sig.strut.end() &&
					past->Sig.strut["dur"].value() > 0.0) {
					set_recording_member(past->Sig, "prog", 100.0);
					set_recording_member(past->Sig, "durLeft", 0.0);
				}
			}
			else if (record_command == auxRecordCommand::AUX_RECORD_PAUSE) {
				set_recording_member(past->Sig, "paused", 1.0);
			}
			else if (record_command == auxRecordCommand::AUX_RECORD_RESUME) {
				set_recording_member(past->Sig, "paused", 0.0);
			}
			return;
		}
		past->Sig.Reset(1);
		past->Sig.SetValue(-1.0);
		return;
	}

	string err;
	const int ok = past->pEnv->playback_backend.control(
		past->pEnv->playback_backend.userdata,
		static_cast<uint64_t>(rounded),
		command,
		err);
	if (ok != 0) {
		past->Sig = *handle_arg;
		if (command == auxPlaybackCommand::AUX_PLAYBACK_STOP) {
			set_playback_member(past->Sig, "repeat_left", 0.0);
			set_playback_member(past->Sig, "prog", 100.0);
		}
		return;
	}
	past->Sig.Reset(1);
	past->Sig.SetValue(-1.0);
}
