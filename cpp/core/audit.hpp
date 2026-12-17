// SPDX-License-Identifier: GPL-2.0-or-later
//
// Audit log, argv JSONL, the preallocated drop counter, and the non-blocking
// client writer (port of internal/engine/ops.go setupLogging / openRotatingPath /
// asyncWriter, auditbound.go, argv.go redaction, reserve.go auditDrops).
//
// The JSON line is Go's slog JSON handler: key order time, level, msg, then the
// With attributes (component, op, request, invocation, pid), then the record's
// attributes. A duration is int64 nanoseconds (log/slog/json_handler.go
// KindDuration), not time.Duration.String — that text is go_duration_text, and it is
// what a lock refusal prints, not what the audit line holds. The golden
// audit-log.golden pins waited as 1500000000.
//
// Rotation is openRotatingPath: under <path>.lock, a file already at
// log_max_bytes is shifted to the lowest missing .<n> slot (a kill after some
// renames left that slot free; shifting from log_keep again would drop one),
// then WS_KILL_POINT("log-rotating"), then the live file becomes .1.
//
// Every batch is written by a self-reexeced `audit-append` helper in its own
// session. The parent kills that session when request_timeout_seconds expires,
// so a kernel write blocked by the audit filesystem cannot retain this process.

#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <expected>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "core/atomic_write.hpp"
#include "sys/mod.hpp"

namespace ws {

/// The names the Go engine writes. R10: file name shapes and JSON field names
/// stay. audit.jsonl is the caller's log_file; the rest are derived.
inline constexpr std::string_view kProgramName = "workspaced";
inline constexpr std::string_view kRequestEnv = "BUILD_SNAPSHOTTER_REQUEST";
inline constexpr std::string_view kReserveDirName = ".reserve";
inline constexpr std::string_view kReserveCounter = "audit-dropped";
inline constexpr uint32_t kAuditLogMode = 0640;
inline constexpr uint32_t kArgvFileMode = 0600;
inline constexpr int64_t kReserveCounterBytes = 4096;
inline constexpr int kDefaultLineMaxBytes = 1 << 20;

/// time.RFC3339Nano for a civil time and a zone offset in seconds east of UTC.
/// Fractional seconds drop trailing zeros; a zero fraction is omitted; a zero
/// offset is "Z" (Go's AppendFormat of RFC3339Nano, measured).
std::string format_rfc3339_nano(int year, int month, int day, int hour, int minute, int second,
                                int nsec, int offset_seconds);

/// A quoted JSON string as slog's JSON handler writes it (HTML escaping off).
/// go1.27.1 has jsonv2 on by default: an invalid UTF-8 byte, a surrogate
/// included, is the raw bytes of U+FFFD (EF BF BD), not the \ufffd escape.
std::string slog_json_string(std::string_view s);

/// A quoted JSON string as encoding/json.Marshal writes it (HTML escaping on:
/// & < > become \u0026 \u003c \u003e). Same invalid-UTF-8 rule as slog_json_string.
std::string argv_json_string(std::string_view s);

/// encoding/json of a float64 (jsonwire.AppendFloat): shortest round-trip,
/// fixed form when 1e-6 <= abs < 1e21, scientific otherwise, one leading zero
/// stripped from a negative exponent. -0 stays -0.
std::string json_float_text(double value);

/// A 12-hex id (ops.go newID()[:12]), for an argv record's ref.
std::string new_short_id();

/// The local civil RFC3339Nano timestamp slog's JSONHandler writes for a
/// record. setupLogging does not force UTC, so an audit record carries the
/// machine's local offset (or Z only when that offset is zero).
std::string audit_rfc3339_now();

/// redactedArgv (argv.go): the object the audit log holds in place of a
/// command line, as JSON text — {"command","project","args","commits","ref"}.
/// WITH_COMMAND is argv/peer_cmdline/caller_cmdline; false is args.
std::string redacted_argv_json(const std::vector<std::string> &words, std::string_view ref,
                               bool with_command);

/// <log_file> with ".jsonl" stripped and "-argv.jsonl" added (argv.go argvFile).
std::string argv_file_path(std::string_view log_file);

/// <state>/.reserve/audit-dropped.
std::string reserve_counter_path(std::string_view state_dir);

/// Open PATH for append with the audit log's rotation. MODE is the mode the
/// file is left at (0640 for the audit log, 0600 for the argv file). The
/// <path>.lock flock is held only for the rotation and the open, as
/// openRotatingPath releases it on return. LOCK_TIMEOUT is the lock_within
/// bound; an uncontended lock returns at once.
std::expected<ovl::sys::UniqueFd, IoError>
open_rotating_path(std::string_view path, int64_t max_bytes, int keep, uint32_t mode,
                   std::chrono::milliseconds lock_timeout);

/// The preallocated counter of refused audit records (reserve.go auditDrops).
/// The file is 4096 bytes from fallocate; the value is the first 32 bytes,
/// "%-31d\n".
class AuditDrops {
public:
    AuditDrops() = default;

    /// Create <state>/.reserve and the counter file if it has no allocated
    /// block yet. An existing full counter is left as it is (fillReserve).
    static std::expected<AuditDrops, IoError>
    fill(std::string_view state_dir, std::chrono::milliseconds lock_timeout);

    const std::string &path() const { return path_; }

    /// Rewrite the counter under an exclusive flock. The function sees the
    /// current value and returns the new one.
    std::expected<int, IoError> update(const std::function<int(int)> &change);

    /// The value, and false when the counter is missing or has no block
    /// (count only reads, shared lock).
    std::pair<int, bool> count() const;

private:
    explicit AuditDrops(std::string path, std::chrono::milliseconds lock_timeout)
        : path_(std::move(path)), lock_timeout_(lock_timeout) {}

    std::string path_;
    std::chrono::milliseconds lock_timeout_{5000};
};

enum class Level { Debug, Info, Warn, Error };

/// Go's slog TextHandler record with the daemon carrier. TextHandler formats
/// time to milliseconds, then writes component/op/invocation/pid before EXTRA.
std::string slog_daemon_text_line(Level level, std::string_view message, std::string_view invocation,
                                  int pid, std::string_view extra = {});

/// One attribute of a record. A list is an argv/args value: the audit line
/// gets the redacted group, the argv file gets the full list.
struct Attr {
    /// Json: TEXT is already-encoded JSON and is inlined as it is (the
    /// redacted group a caller made itself, an argv reference). Its value for
    /// a reader is that object, never a string.
    enum class Kind { String, Int, Uint, Float, Bool, Duration, List, Json, Time };

    std::string key;
    Kind kind = Kind::String;
    std::string text;
    int64_t i = 0;
    uint64_t u = 0;
    double f = 0;
    bool b = false;
    std::vector<std::string> list;
    /// Time: seconds since the Unix epoch (i), nanoseconds under them, and
    /// the zone offset in seconds east of UTC. Go logs a time.Time value: the
    /// text handler prints RFC3339Milli, the JSON handler RFC3339Nano.
    int32_t nanos = 0;
    int32_t offset = 0;

    static Attr str(std::string key, std::string value);
    static Attr integer(std::string key, int64_t value);
    static Attr uinteger(std::string key, uint64_t value);
    static Attr floating(std::string key, double value);
    static Attr boolean(std::string key, bool value);
    static Attr duration(std::string key, std::chrono::nanoseconds value);
    static Attr argv(std::string key, std::vector<std::string> words);
    /// Attr::Kind::Json: TEXT is a JSON value already encoded.
    static Attr json(std::string key, std::string encoded);
    /// Attr::Kind::Time: a Go time.Time value in the zone OFFSET_SECONDS east
    /// of UTC.
    static Attr time(std::string key, int64_t unix_sec, int32_t nsec, int32_t offset_seconds = 0);
};

/// What setupLogging attaches to every record of one process.
struct LogIdentity {
    std::string component{kProgramName};
    std::string op;
    std::string request; ///< empty when op is "daemon" (the daemon names each request itself)
    std::string invocation;
    int pid = 0;
    bool has_request = true;
};

struct LogConfig {
    /// Config.path: audit-append restores this unexported Go field after
    /// decoding the complete Config supplied below.
    std::string config_path;
    std::string log_file;
    std::string state_dir;
    /// json.Marshal of the complete Go Config, not an audit-specific subset.
    std::string config_json;
    int64_t log_max_bytes = 16LL << 20;
    int log_keep = 4;
    std::chrono::milliseconds lock_timeout{5000};
    /// Go Config.RequestTimeoutSeconds: audit-append's exact runHelper bound
    /// (auditbound.go cfg.fsTimeout()).
    std::chrono::milliseconds helper_bound{5000};
    /// Go's flushAudit and Close wait helper_bound+2s.
    std::chrono::milliseconds append_bound{7000};
};

/// `audit-append`: one JSON request on stdin, one JSON reply on stdout.
/// It is the bounded audit writer's isolated helper, matching Go's
/// workspaced audit-append dispatch.
int audit_append_main();

/// Encode one slog JSONHandler record. The field order is time, level, msg,
/// setupLogging's identity fields, then ATTRS. Callers use this one encoder for
/// all audit JSONL records, including request-child WARN and ERROR records.
std::string audit_json_record(const LogIdentity &identity, Level level, std::string_view message,
                              const std::vector<Attr> &attrs);

/// Where an audit record goes, as Go's auditLogger: finishUps writes through it
/// (journal.go:230, 266). AuditSession is the production sink; a test hands a
/// recorder that keeps the line and the keys, so finish_ups / RecoveryPass need
/// no log file, state dir or thread there.
class AuditRecordSink {
public:
    virtual ~AuditRecordSink() = default;
    virtual void record(Level level, std::string_view message, std::vector<Attr> attrs) = 0;
    /// daemon.go flushAudit: returns when the records queued so far are in
    /// the log, or at the sink's bound. The control server calls it before a
    /// refusal's reply and after a request's finished record. A sink with no
    /// queue of its own (a recorder) returns at once.
    virtual void flush() {}
};

/// What the control server's request records are written to: the audit log
/// with its argv file in production (AuditSession, an AuditRecordSink), a
/// recorder in a test that reads the records back. daemon.go handle's
/// `logger` is the one sink of both the text log on stderr and the audit log;
/// here only the audit log is kept, because the text log is not a file this
/// server has.
class RequestAudit {
public:
    virtual ~RequestAudit() = default;
    /// level, msg and the attributes in the order the record carries them
    /// (the daemon's With attributes first, then the record's).
    virtual void request_record(Level level, std::string_view msg, const std::vector<Attr> &attrs) = 0;
    /// The full words of a request's command line (its carrier's
    /// peer_cmdline), under REF: the argv file holds them, the audit records
    /// carry the redacted group under the same ref. Go's With writes this
    /// once per request (redactingHandler.WithAttrs).
    /// NO_WORDS writes the line of a request line that could not be read:
    /// Go's nil argv, which the file holds as null.
    virtual void request_command_line(std::string_view key, const std::vector<std::string> &words,
                                      std::string_view ref, std::string_view request,
                                      bool no_words = false) = 0;
    /// The id this process's argv file holds on every line: Go's requestID,
    /// which in the daemon is the daemon's own invocation id (ops.go
    /// setupLogging). Empty from a sink that writes no argv file.
    virtual std::string request_argv_id() const = 0;
    /// daemon.go flushAudit.
    virtual void request_flush() = 0;
};

/// The audit log's sink. record() queues one JSON line and returns; flush()
/// waits until that line has been appended or counted as dropped. It is an
/// AuditRecordSink because it is one: the control server hands it to its
/// request records through the sink interface (control_server.hpp
/// RequestAudit is that interface widened by flush).
class AuditSession final : public AuditRecordSink, public RequestAudit {
public:
    static std::expected<std::unique_ptr<AuditSession>, IoError> open(
        LogConfig config, std::string_view op, std::optional<LogIdentity> identity = std::nullopt);

    AuditSession(const AuditSession &) = delete;
    AuditSession &operator=(const AuditSession &) = delete;
    ~AuditSession();

    const LogIdentity &identity() const { return identity_; }
    std::string argv_path() const { return argv_file_path(config_.log_file); }

    void record(Level level, std::string_view message, std::vector<Attr> attrs) override;
    /// Returns when the records queued so far are appended, or when
    /// append_bound elapses. On the bound, the un-drained queue and the batch
    /// the append thread is inside are counted in .reserve/audit-dropped, as
    /// Close does when its wait expires (auditbound.go).
    void flush() override;

    void request_record(Level level, std::string_view msg, const std::vector<Attr> &attrs) override {
        record(level, msg, attrs);
    }
    void request_command_line(std::string_view key, const std::vector<std::string> &words,
                              std::string_view ref, std::string_view request,
                              bool no_words = false) override;
    void request_flush() override { flush(); }
    std::string request_argv_id() const override { return identity_.invocation; }

private:
    struct Item {
        std::string line;
        bool argv = false;
    };
    struct Impl;

    AuditSession(LogConfig config, LogIdentity identity, std::shared_ptr<Impl> impl);

    static void audit_thread(std::shared_ptr<Impl> impl);
    static bool append_batch(Impl &impl, std::vector<std::string> records, std::vector<std::string> argvs);
    static int take_undrained(Impl &impl);
    static void count_drop(AuditDrops &drops, int n);

    void enqueue(Item item);

    LogConfig config_;
    LogIdentity identity_;
    std::shared_ptr<Impl> impl_;
    std::thread thread_;
};

/// The client's stderr writer (ops.go asyncWriter). write() never waits for
/// the reader: a full queue drops the segment and counts it. A line that
/// reaches line_max and continues is followed, in the stream, by
/// "[line truncated after N bytes]\n"; the line's own bytes are not removed.
class ClientWriter {
public:
    ClientWriter(std::string name, std::function<void(std::string_view)> out, int depth = 256);
    ClientWriter(const ClientWriter &) = delete;
    ClientWriter &operator=(const ClientWriter &) = delete;
    ~ClientWriter();

    void set_line_max(int n);
    void write(std::string_view bytes);
    void flush();
    int64_t dropped() const;

private:
    void queue_or_drop(std::string segment);
    void emit_line(const std::string &line);
    void run();

    std::string name_;
    std::function<void(std::string_view)> out_;
    int depth_;
    int line_max_ = kDefaultLineMaxBytes;

    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::deque<std::string> queue_;
    std::string partial_;
    std::vector<std::string> decisive_;
    int64_t dropped_ = 0;
    bool closed_ = false;
    bool flushed_ = false;
    std::thread thread_;
};

/// One line of the argv file (argv.go argvSink.write). NO_WORDS is a request
/// line that could not be read, whose argv is a nil slice in Go and marshals
/// as null. Exposed because a request's command line can reach that file
/// twice (the server writes its carrier's peer_cmdline itself and the
/// session rewrites the same group), and a test needs the very bytes the
/// writer emits to tell the two back apart.
std::string argv_line(const std::vector<std::string> &words, bool no_words, std::string_view key,
                      std::string_view ref, std::string_view request);

} // namespace ws
