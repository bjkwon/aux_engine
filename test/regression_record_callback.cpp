#include <auxe/auxe.h>

#include <cerrno>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
// MSVC has no <unistd.h>; the POSIX descriptor calls used by capture_stdout()
// live in <io.h> under underscore-prefixed names.
#include <fcntl.h>
#include <io.h>
#ifndef STDOUT_FILENO
#define STDOUT_FILENO 1
#endif
using ssize_t = long long;
static int pipe(int fds[2]) { return _pipe(fds, 4096, _O_BINARY); }
static int dup(int fd) { return _dup(fd); }
static int dup2(int fd1, int fd2) { return _dup2(fd1, fd2); }
static int close(int fd) { return _close(fd); }
static ssize_t read(int fd, void* buf, size_t n) {
  return _read(fd, buf, static_cast<unsigned int>(n));
}
#else
#include <unistd.h>
#endif

namespace fs = std::filesystem;

struct Session {
  auxContext* ctx = nullptr;
  auxConfig cfg{};
  fs::path dir;
  std::string err;

  explicit Session(const std::string& name) {
    dir = fs::temp_directory_path() / "auxe_regression_record_callback" / name;
    std::error_code ec;
    fs::remove_all(dir, ec);
    fs::create_directories(dir, ec);
    if (ec) {
      err = "Could not create temp dir: " + dir.string();
      return;
    }

    cfg.sample_rate = 22050;
    cfg.display_precision = 6;
    cfg.display_limit_x = 64;
    cfg.display_limit_y = 64;
    cfg.display_limit_bytes = 512;
    cfg.display_limit_str = 512;
    cfg.search_paths = {dir.string()};
    cfg.debug_hook = nullptr;

    ctx = aux_init(&cfg);
    if (!ctx) {
      err = "aux_init returned null.";
    }
  }

  ~Session() {
    if (ctx) {
      aux_close(ctx);
      ctx = nullptr;
    }
  }

  bool ok() const { return err.empty() && ctx != nullptr; }
};

static bool write_file(const fs::path& path, const std::string& body, std::string& err) {
  std::ofstream out(path);
  if (!out) {
    err = "Failed to write file: " + path.string();
    return false;
  }
  out << body;
  return true;
}

static bool define_register(Session& s, const std::string& udfName) {
  if (!s.ok()) return false;
  std::string err;
  if (aux_define_udf(s.ctx, udfName, s.dir.string(), err) != 0) {
    s.err = "aux_define_udf(" + udfName + ") failed: " + err;
    return false;
  }
  if (aux_register_udf(s.ctx, udfName) != 0) {
    s.err = "aux_register_udf(" + udfName + ") failed.";
    return false;
  }
  return true;
}

static std::string capture_stdout(const std::function<int()>& fn, int& rc, std::string& err) {
  int pipefd[2];
  if (pipe(pipefd) != 0) {
    err = std::string("pipe() failed: ") + std::strerror(errno);
    rc = -1;
    return {};
  }

  fflush(stdout);
  const int saved = dup(STDOUT_FILENO);
  if (saved < 0) {
    err = std::string("dup() failed: ") + std::strerror(errno);
    close(pipefd[0]);
    close(pipefd[1]);
    rc = -1;
    return {};
  }

  if (dup2(pipefd[1], STDOUT_FILENO) < 0) {
    err = std::string("dup2() failed: ") + std::strerror(errno);
    close(saved);
    close(pipefd[0]);
    close(pipefd[1]);
    rc = -1;
    return {};
  }
  close(pipefd[1]);

  rc = fn();

  fflush(stdout);
  if (dup2(saved, STDOUT_FILENO) < 0) {
    err = std::string("dup2(restore) failed: ") + std::strerror(errno);
  }
  close(saved);

  std::string out;
  char buffer[512];
  ssize_t nread = 0;
  while ((nread = read(pipefd[0], buffer, sizeof(buffer))) > 0) {
    out.append(buffer, static_cast<size_t>(nread));
  }
  if (nread < 0 && err.empty()) {
    err = std::string("read() failed: ") + std::strerror(errno);
  }
  close(pipefd[0]);
  return out;
}

static bool invoke_and_expect(Session& s,
                              uint64_t sessionId,
                              const std::string& callbackName,
                              const auxRecordCallbackPayload& payload,
                              const std::string& expectedStdout,
                              std::string& err) {
  std::string preview;
  int rc = 0;
  const std::string captured = capture_stdout([&]() {
    return aux_invoke_record_callback(&s.ctx, sessionId, callbackName, payload, s.cfg, preview);
  }, rc, err);
  if (!err.empty()) {
    return false;
  }
  if (rc != 0) {
    err = "aux_invoke_record_callback failed rc=" + std::to_string(rc) + " msg=" + preview;
    return false;
  }
  if (captured != expectedStdout) {
    err = "Unexpected callback stdout. expected=[" + expectedStdout + "] actual=[" + captured + "]";
    return false;
  }
  return true;
}

static auxRecordCallbackPayload payload_for(int callbackIndex, int sampleRate, int channels, std::vector<double> interleaved) {
  auxRecordCallbackPayload payload;
  payload.sample_rate = sampleRate;
  payload.num_channels = channels;
  payload.callback_index = callbackIndex;
  payload.interleaved = std::move(interleaved);
  return payload;
}

static bool case_persistent_scalar_out_and_reset(std::string& err) {
  Session s("case_persistent_scalar_out_and_reset");
  if (!s.ok()) { err = s.err; return false; }
  if (!write_file(s.dir / "recpersist.aux",
                  "function [out] = recpersist(in)\n"
                  "if in.?index==0\n"
                  "    out = 0\n"
                  "else\n"
                  "    out += 1\n"
                  "end\n"
                  "printf(\"%d %d\\n\", in.?index, out)\n",
                  s.err) ||
      !define_register(s, "recpersist")) { err = s.err; return false; }

  if (!invoke_and_expect(s, 101, "recpersist", payload_for(0, 8000, 1, {}), "0 0\n", err)) return false;
  if (!invoke_and_expect(s, 101, "recpersist", payload_for(1, 8000, 1, {0.1, 0.2, 0.3}), "1 1\n", err)) return false;
  if (!invoke_and_expect(s, 101, "recpersist", payload_for(2, 8000, 1, {0.4, 0.5}), "2 2\n", err)) return false;

  if (!invoke_and_expect(s, 202, "recpersist", payload_for(0, 8000, 1, {}), "0 0\n", err)) return false;
  if (!invoke_and_expect(s, 202, "recpersist", payload_for(1, 8000, 1, {0.9}), "1 1\n", err)) return false;
  return true;
}

static bool case_data_length_accumulates_per_session(std::string& err) {
  Session s("case_data_length_accumulates_per_session");
  if (!s.ok()) { err = s.err; return false; }
  if (!write_file(s.dir / "recdata.aux",
                  "function [out] = recdata(in)\n"
                  "if in.?index==0\n"
                  "    out = 0\n"
                  "else\n"
                  "    out += in.?data.length\n"
                  "end\n"
                  "printf(\"%d %d %d\\n\", in.?index, in.?fs, out)\n",
                  s.err) ||
      !define_register(s, "recdata")) { err = s.err; return false; }

  if (!invoke_and_expect(s, 303, "recdata", payload_for(0, 12000, 1, {}), "0 12000 0\n", err)) return false;
  if (!invoke_and_expect(s, 303, "recdata", payload_for(1, 12000, 1, {0.1, 0.2, 0.3}), "1 12000 3\n", err)) return false;
  if (!invoke_and_expect(s, 303, "recdata", payload_for(2, 12000, 1, {0.4, 0.5, 0.6, 0.7}), "2 12000 7\n", err)) return false;

  if (!invoke_and_expect(s, 404, "recdata", payload_for(0, 12000, 1, {}), "0 12000 0\n", err)) return false;
  if (!invoke_and_expect(s, 404, "recdata", payload_for(1, 12000, 1, {0.8, 0.9}), "1 12000 2\n", err)) return false;
  return true;
}

static bool case_user_style_callback_syntax(std::string& err) {
  Session s("case_user_style_callback_syntax");
  if (!s.ok()) { err = s.err; return false; }
  if (!write_file(s.dir / "cb1.aux",
                  "function out=cb1(in)\n"
                  "if in.?index==0\n"
                  "    out = 0\n"
                  "    printf(\"%d:\\n\",in.?index)\n"
                  "elseif in.?index==1\n"
                  "    out = in.?data\n"
                  "    val=rms(in.?data)\n"
                  "    printf(\"%d:%.2f\\n\",in.?index, val)\n"
                  "else\n"
                  "    out ++= in.?data\n"
                  "    val=rms(in.?data)\n"
                  "    printf(\"%d:%.2f\\n\",in.?index, val)\n"
                  "end\n",
                  s.err) ||
      !define_register(s, "cb1")) { err = s.err; return false; }

  if (!invoke_and_expect(s, 505, "cb1", payload_for(0, 8000, 1, {}), "0:\n", err)) return false;
  if (!invoke_and_expect(s, 505, "cb1", payload_for(1, 8000, 1, {0.5, -0.5, 0.5, -0.5}), "1:-3.01\n", err)) return false;
  if (!invoke_and_expect(s, 505, "cb1", payload_for(2, 8000, 1, {0.25, -0.25, 0.25, -0.25}), "2:-9.03\n", err)) return false;
  return true;
}

// A recording callback can carry filter state and event arrays across blocks.
// This exercises the existing callback mechanism, not progressive assignment.
static bool case_loud_block_detector(std::string& err) {
  Session s("case_loud_block_detector");
  if (!s.ok()) { err = s.err; return false; }
  if (!write_file(s.dir / "loudblocks.aux",
                  "function [times,levels,state] = loudblocks(in)\n"
                  "if in.?index==0\n"
                  "    times=[]\n"
                  "    levels=[]\n"
                  "    state=0\n"
                  "else\n"
                  "    [filtered,state]=filt(in.?data,[0.5 0.5],1,state)\n"
                  "    level=rms(filtered)\n"
                  "    if level > -20\n"
                  "        times ++= (in.?index-1)*10\n"
                  "        levels ++= level\n"
                  "        printf(\"%.0f %.2f\\n\",(in.?index-1)*10,level)\n"
                  "    end\n"
                  "end\n", s.err) ||
      !define_register(s, "loudblocks")) { err = s.err; return false; }

  if (!invoke_and_expect(s, 808, "loudblocks", payload_for(0, 8000, 1, {}), "", err)) return false;
  if (!invoke_and_expect(s, 808, "loudblocks", payload_for(1, 8000, 1, std::vector<double>(80, 0.2)), "0 -11.01\n", err)) return false;
  if (!invoke_and_expect(s, 808, "loudblocks", payload_for(2, 8000, 1, std::vector<double>(80, 0.2)), "10 -10.97\n", err)) return false;
  if (!invoke_and_expect(s, 808, "loudblocks", payload_for(3, 8000, 1, std::vector<double>(80, 0.0)), "", err)) return false;
  if (aux_set_handle_values(s.ctx, "detector", {808}) != 0 ||
      aux_attach_record_callback_outputs_to_handle(s.ctx, 808, 808) != 0) {
    err = "Could not attach detector outputs.";
    return false;
  }
  auto members = aux_get_struct(s.ctx, "detector");
  if (members.count("times") == 0 || members.count("levels") == 0 ||
      aux_vector_length(members["times"]) != 2 || aux_vector_length(members["levels"]) != 2) {
    err = "Detector outputs do not contain two aligned events.";
    return false;
  }
  double times[2], levels[2];
  if (aux_copy_vector(members["times"], times, 2) != 2 ||
      aux_copy_vector(members["levels"], levels, 2) != 2 ||
      times[0] != 0 || times[1] != 10 ||
      std::abs(levels[0] - (-11.01)) > 0.01 || std::abs(levels[1] - (-10.97)) > 0.01) {
    err = "Detector event arrays contain unexpected timestamps or levels.";
    return false;
  }
  return true;
}

static bool case_outputs_attach_to_handle(std::string& err) {
  Session s("case_outputs_attach_to_handle");
  if (!s.ok()) { err = s.err; return false; }
  if (!write_file(s.dir / "multiout.aux",
                  "function [out,level] = multiout(in)\n"
                  "if in.?index==0\n"
                  "    out = []\n"
                  "    level = 0\n"
                  "else\n"
                  "    out ++= in.?data\n"
                  "    level = in.?index\n"
                  "end\n",
                  s.err) ||
      !define_register(s, "multiout")) { err = s.err; return false; }

  if (!invoke_and_expect(s, 606, "multiout", payload_for(0, 8000, 1, {}), "", err)) return false;
  if (!invoke_and_expect(s, 606, "multiout", payload_for(1, 8000, 1, {0.1, 0.2, 0.3}), "", err)) return false;
  if (aux_set_handle_values(s.ctx, "h", {606}) != 0) {
    err = "aux_set_handle_values failed.";
    return false;
  }
  if (aux_attach_record_callback_outputs_to_handle(s.ctx, 606, 606) != 0) {
    err = "aux_attach_record_callback_outputs_to_handle failed.";
    return false;
  }

  auto members = aux_get_struct(s.ctx, "h");
  if (members.find("out") == members.end() || members.find("level") == members.end()) {
    err = "Expected callback outputs to be attached as handle members.";
    return false;
  }
  if (!aux_is_audio(members["out"]) || aux_flatten_channel_length(members["out"], 0) != 3) {
    err = "Unexpected attached audio length for h.out.";
    return false;
  }
  return true;
}

static bool case_reserved_output_name_rejected(std::string& err) {
  Session s("case_reserved_output_name_rejected");
  if (!s.ok()) { err = s.err; return false; }
  if (!write_file(s.dir / "badcb.aux",
                  "function [prog] = badcb(in)\n"
                  "prog = 1\n",
                  s.err) ||
      !define_register(s, "badcb")) { err = s.err; return false; }

  std::string preview;
  const int rc = aux_invoke_record_callback(&s.ctx, 707, "badcb", payload_for(0, 8000, 1, {}), s.cfg, preview);
  if (rc == 0) {
    err = "Reserved callback output name unexpectedly succeeded.";
    return false;
  }
  if (preview.find("reserved") == std::string::npos) {
    err = "Reserved-name rejection message was not surfaced.";
    return false;
  }
  return true;
}

static bool case_playback_devices(std::string& err) {
  Session s("playback_devices");
  if (!s.ok()) { err = s.err; return false; }
  if (!write_file(s.dir / "playmethods.aux",
                  "function h = playmethods(x,d)\n"
                  "a=x.play;\n"
                  "b=x.play();\n"
                  "h=play(d,x,2);\n", err) || !define_register(s, "playmethods")) return false;
  struct Probe {
    uint64_t id = 0;
    int repeat = 0;
    int device = -1;
    int reuse = 0;
  } probe;
  auxPlaybackBackend backend{};
  backend.userdata = &probe;
  backend.start = [](void* owner, uint64_t id, AuxObj audio, int repeat, int reuse, string&) {
    *static_cast<Probe*>(owner) = {id, repeat, -1, reuse};
    return int(aux_is_audio(audio));
  };
  auto deviceStart = [](void* owner, uint64_t id, AuxObj audio, int repeat, int device, string& msg) {
    if (device > 2) { msg = "unknown output"; return 0; }
    *static_cast<Probe*>(owner) = {id, repeat, device, 0};
    return int(aux_is_audio(audio));
  };
  auto check = [&](const string& expr, bool success = true) {
    string preview;
    if ((aux_eval(&s.ctx, expr, s.cfg, preview) == 0) == success) return true;
    err = expr + " returned " + preview;
    return false;
  };
  if (aux_install_playback_backend(s.ctx, backend) || !check("x=silence(100)") ||
      !check("play(0,x)") || !check("play(1,x)", false) ||
      aux_install_playback_backend(s.ctx, backend, nullptr, nullptr, deviceStart) ||
      !check("playmethods(x,1)") || probe.device != 1 || probe.repeat != 2 ||
      !check("x.play") || probe.repeat != 1 || !check("x.play()") || probe.repeat != 1 ||
      !check("x.play(3)") || probe.repeat != 3 || probe.device != -1 ||
      !check("play(0,x)") || probe.device != 0 || !check("play(1,x)") || probe.device != 1 ||
      probe.repeat != 1 || !check("h=play(2,x,4)") || probe.device != 2 || probe.repeat != 4)
    return false;
  const auto id = probe.id;
  if (!check("h.play()", false) || !check("h.play(x)") || probe.id != id || !probe.reuse ||
      !check("play(h,x,2)") || probe.id != id || probe.repeat != 2 || !probe.reuse ||
      !check("play([1 2],x)", false) || !check("play(1,2)", false) ||
      !check("play(-1,x)", false) || !check("play(1.5,x)", false) ||
      !check("play(1,x,0)", false) || !check("play(1,x,1.5)", false) ||
      !check("play(3,x)", false) || probe.id != id ||
      aux_install_playback_backend(s.ctx, backend) || !check("play(1,x)", false))
    return false;
  return true;
}

static bool case_playback_callback(std::string& err) {
  Session s("playback");
  if (!s.ok()) { err = s.err; return false; }
  if (!write_file(s.dir / "playprobe.aux",
                  "function [received,last,ended] = playprobe(in)\n"
                  "if in.?index == 0\n"
                  "    received = in.user\n"
                  "else\n"
                  "    received += length(in.?data)\n"
                  "end\n"
                  "last = in.position\n"
                  "ended = in.done\n", err) || !define_register(s, "playprobe")) return false;

  struct Probe {
    uint64_t id = 0;
    auxPlaybackCallbackSpec spec{};
    int repeats = 0;
  } probe;
  auxPlaybackBackend backend{};
  backend.userdata = &probe;
  backend.start = [](void* owner, uint64_t, AuxObj, int repeat, int, string&) {
    static_cast<Probe*>(owner)->repeats = repeat;
    return 1;
  };
  auto start = [](void* owner, uint64_t id, AuxObj audio, const auxPlaybackCallbackSpec& spec, string&) {
    auto& p = *static_cast<Probe*>(owner);
    p.id = id;
    p.spec = spec;
    return int(aux_is_audio(audio));
  };
  auto eval = [&](const string& expr) { return aux_eval(&s.ctx, expr, s.cfg, err) == 0; };
  if (aux_install_playback_backend(s.ctx, backend) || !eval("x=silence(10)") ||
      eval("p=play(x,20,\"playprobe\")") ||
      aux_install_playback_backend(s.ctx, backend, nullptr, start) ||
      !eval("q=play(x,3)") || probe.repeats != 3 ||
      eval("p=play(x,0,\"playprobe\")") || eval("p=play(x,10,\"no_such_udf\")") ||
      !eval("p=play(x,20,\"playprobe\",5)") || !probe.id ||
      probe.spec.interval_ms != 20 || probe.spec.name != "playprobe") {
    err = "Unexpected playback dispatch: " + err;
    return false;
  }
  auxPlaybackCallbackPayload block;
  block.sample_rate = 8000;
  block.total = 5;
  block.num_channels = 2;
  map<uint64_t, AuxObj> graphics;
  for (int count : {5, 2, 3}) {
    block.interleaved.assign(2 * count, 0.25);
    if (block.callback_index) block.position += count;
    block.done = block.position == block.total;
    if (aux_invoke_playback_callback(s.ctx, probe.id, probe.spec, block, graphics, err)) return false;
    const auto fields = aux_get_struct(s.ctx, "p");
    auto matches = [&](const string& field, double expected) {
      double value = 0;
      auto it = fields.find(field);
      return it != fields.end() && aux_copy_vector(it->second, &value, 1) == 1 && value == expected;
    };
    if (!matches("received", 5 + block.position) || !matches("last", block.position) ||
        !matches("ended", block.done) || !graphics.empty()) {
      err = "Playback output persistence, position or completion mismatch";
      return false;
    }
    ++block.callback_index;
  }
  return true;
}

static bool case_record_reassignment(std::string& err) {
  Session s("case_record_reassignment");
  if (!s.ok()) { err = s.err; return false; }
  if (!write_file(s.dir / "recprobe.aux", "function level=recprobe(in)\nlevel=in.?index\n", err))
    return false;

  struct Probe {
    Session& session;
    uint64_t id = 0;
  } probe{s};
  auxPlaybackBackend backend{};
  backend.userdata = &probe;
  backend.start = [](void*, uint64_t, AuxObj, int, int, string&) { return 1; };
  backend.record_async_start = [](void* owner, uint64_t id, const auxAsyncRecordSpec& spec, string& error) {
    // The GUI reloads the callback while aux_eval is still evaluating the assignment.
    auto& p = *static_cast<Probe*>(owner);
    p.id = id;
    if (define_register(p.session, spec.callback_name)) return 1;
    error = p.session.err;
    return 0;
  };
  if (aux_install_playback_backend(s.ctx, backend)) return false;
  for (int take = 0; take < 3; ++take) {
    const auto previous = probe.id;
    if (aux_eval(&s.ctx, "rh=record(0,2050,1,100).recprobe", s.cfg, err)) return false;
    auto fields = aux_get_struct(s.ctx, "rh");
    double id = 0;
    if (previous == probe.id || !fields.count("id") ||
        aux_copy_vector(fields.at("id"), &id, 1) != 1 || id != probe.id || aux_get_var(s.ctx, "recprobe")) {
      err = "Expected a fresh recording handle assigned only to rh.";
      return false;
    }
    err.clear();
    if (!invoke_and_expect(s, probe.id, "recprobe", payload_for(0, 22050, 1, {}), "", err) ||
        aux_attach_record_callback_outputs_to_handle(s.ctx, probe.id, probe.id) ||
        aux_update_runtime_handle_members(s.ctx, probe.id, {{"active", 0.0}}) ||
        aux_eval(&s.ctx, "saved=rh.level;", s.cfg, err)) return false;
  }
  return true;
}

int main() {
  std::string err;

  if (!case_record_reassignment(err)) {
    std::cerr << "FAIL: case_record_reassignment: " << err << "\n";
    return 1;
  }
  if (!case_playback_devices(err)) {
    std::cerr << "FAIL: case_playback_devices: " << err << "\n";
    return 1;
  }
  if (!case_playback_callback(err)) {
    std::cerr << "FAIL: case_playback_callback: " << err << "\n";
    return 1;
  }
  if (!case_persistent_scalar_out_and_reset(err)) {
    std::cerr << "FAIL: case_persistent_scalar_out_and_reset: " << err << "\n";
    return 1;
  }

  if (!case_data_length_accumulates_per_session(err)) {
    std::cerr << "FAIL: case_data_length_accumulates_per_session: " << err << "\n";
    return 1;
  }

  if (!case_user_style_callback_syntax(err)) {
    std::cerr << "FAIL: case_user_style_callback_syntax: " << err << "\n";
    return 1;
  }

  if (!case_loud_block_detector(err)) {
    std::cerr << "FAIL: case_loud_block_detector: " << err << "\n";
    return 1;
  }

  if (!case_outputs_attach_to_handle(err)) {
    std::cerr << "FAIL: case_outputs_attach_to_handle: " << err << "\n";
    return 1;
  }

  if (!case_reserved_output_name_rejected(err)) {
    std::cerr << "FAIL: case_reserved_output_name_rejected: " << err << "\n";
    return 1;
  }

  std::cout << "PASS: regression_record_callback (all cases)\n";
  return 0;
}
