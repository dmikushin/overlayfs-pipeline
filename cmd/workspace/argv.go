package main

// Command lines in the audit log (review X-2). The audit log is the group's
// to read (explain, logs, operators), and a request's arguments may carry a
// secret. So every argv/args attribute reaches the audit log only in its
// redacted form {command, project, args (count), commits, ref}, and the full
// list goes to a service-only file next to it (<log>-argv.jsonl, 0600) under
// the same ref; explain/logs -full-argv read it (and are audited). String
// attributes of the request's first process have the request's secret
// arguments replaced by <arg#N> as well.

import (
	"context"
	"encoding/json"
	"fmt"
	"log/slog"
	"os"
	"slices"
	"sort"
	"strings"
	"time"
	"unicode/utf8"
)

// argvFileMode: the full command lines are the service's only.
const argvFileMode = 0600

func argvFile(cfg *Config) string {
	return strings.TrimSuffix(cfg.LogFile, ".jsonl") + "-argv.jsonl"
}

// secretMinLen: a request argument this long or longer is replaced inside
// log text; 1-3 byte arguments are kept (they would mangle every line).
const secretMinLen = 4

// requestSecrets returns the request arguments that are hidden in log text
// (defense in depth; the engine does not echo arguments): for exec, whose
// command is arbitrary, every positional argument (after exec's own flags,
// whose values the daemon checks against fixed patterns) of at least
// secretMinLen bytes that is not itself a flag. Only `exec` requests had
// such arguments; no client can send one any more, but audit logs written by
// a previous release still hold them, and explain/logs of such a request
// must still hide them. The key is the argument's index in argv.
func requestSecrets(argv []string) map[int]string {
	out := map[int]string{}
	if len(argv) == 0 || argv[0] != "exec" {
		return out
	}
	schema := requestSchemas[argv[0]]
	i := 1
	for i < len(argv) && strings.HasPrefix(argv[i], "-") && argv[i] != "--" {
		name := strings.TrimLeft(argv[i], "-")
		if n, _, ok := strings.Cut(name, "="); ok {
			name = n
		} else if _, ok := schema.values[name]; ok {
			i++
		}
		i++
	}
	// The project's name is the engine's identifier (in snapshot names,
	// records): an argument equal to it is not hidden, or every line naming
	// the project would be mangled.
	project := flagValue(argv[1:], "project")
	for ; i < len(argv); i++ {
		a := argv[i]
		if len(a) >= secretMinLen && !strings.HasPrefix(a, "-") && !oidPattern.MatchString(a) && a != project {
			out[i] = a
		}
	}
	return out
}

// argRedactor replaces every occurrence of each secret by <arg#N>, longest
// first.
func argRedactor(argv []string) *strings.Replacer {
	secrets := requestSecrets(argv)
	keys := make([]int, 0, len(secrets))
	for k := range secrets {
		keys = append(keys, k)
	}
	sort.SliceStable(keys, func(i, j int) bool { return len(secrets[keys[i]]) > len(secrets[keys[j]]) })
	var pairs []string
	for _, k := range keys {
		pairs = append(pairs, secrets[k], fmt.Sprintf("<arg#%d>", k))
	}
	return strings.NewReplacer(pairs...)
}

// redactedArgv is what the audit log holds of a command line.
func redactedArgv(argv []string, ref string, withCommand bool) slog.Value {
	attrs := []slog.Attr{}
	rest := argv
	if withCommand && len(argv) > 0 {
		attrs = append(attrs, slog.String("command", argv[0]))
		rest = argv[1:]
		if p := flagValue(rest, "project"); p != "" {
			attrs = append(attrs, slog.String("project", p))
		}
	}
	attrs = append(attrs, slog.Int("args", len(rest)))
	var commits []string
	for _, a := range rest {
		if oidPattern.MatchString(a) {
			commits = append(commits, a)
		}
	}
	if len(commits) > 0 {
		attrs = append(attrs, slog.Any("commits", commits))
	}
	attrs = append(attrs, slog.String("ref", ref))
	return slog.GroupValue(attrs...)
}

// argvSink queues the full command lines (one JSON line per ref) for the
// service-only argv file, written by the same bounded append helper as the
// audit log (auditbound.go): no thread of this process writes that file.
type argvSink struct {
	sink *auditBounded
}

func (s *argvSink) write(ref, key string, argv []string) {
	if s == nil || s.sink == nil {
		return
	}
	data, _ := json.Marshal(map[string]any{"time": time.Now().Format(time.RFC3339Nano), "request": requestID, "ref": ref, "key": key, "argv": argv})
	s.sink.enqueueArgv(append(data, '\n'))
}

// redactingHandler rewrites argv/args attributes (and secrets in strings)
// before they reach the group-readable audit log.
type redactingHandler struct {
	inner  slog.Handler
	sink   *argvSink
	hide   *strings.Replacer // the request's secrets; nil outside its first process
	prefix []slog.Attr       // already rewritten by WithAttrs
}

func (h *redactingHandler) rewrite(a slog.Attr) slog.Attr {
	if a.Key == "argv" || a.Key == "args" {
		if list, ok := a.Value.Any().([]string); ok {
			ref := newID()[:12]
			h.sink.write(ref, a.Key, list)
			return slog.Attr{Key: a.Key, Value: redactedArgv(list, ref, a.Key == "argv")}
		}
	}
	// A peer's command line (R8's audit of who sent a request) is a command
	// line too: redacted like argv, kept in full only in the argv file.
	if (a.Key == "peer_cmdline" || a.Key == "caller_cmdline") && a.Value.Kind() == slog.KindString {
		list := strings.Fields(a.Value.String())
		ref := newID()[:12]
		h.sink.write(ref, a.Key, list)
		return slog.Attr{Key: a.Key, Value: redactedArgv(list, ref, true)}
	}
	if h.hide != nil && freeText[a.Key] && a.Value.Kind() == slog.KindString {
		return slog.String(a.Key, h.hide.Replace(a.Value.String()))
	}
	return a
}

func (h *redactingHandler) Enabled(ctx context.Context, l slog.Level) bool {
	return h.inner.Enabled(ctx, l)
}

func (h *redactingHandler) Handle(ctx context.Context, r slog.Record) error {
	msg := r.Message
	if h.hide != nil {
		msg = h.hide.Replace(msg)
	}
	out := slog.NewRecord(r.Time, r.Level, msg, r.PC)
	r.Attrs(func(a slog.Attr) bool {
		out.AddAttrs(h.rewrite(a))
		return true
	})
	return h.inner.Handle(ctx, out)
}

func (h *redactingHandler) WithAttrs(attrs []slog.Attr) slog.Handler {
	rewritten := make([]slog.Attr, len(attrs))
	for i, a := range attrs {
		rewritten[i] = h.rewrite(a)
	}
	return &redactingHandler{inner: h.inner.WithAttrs(rewritten), sink: h.sink, hide: h.hide}
}

func (h *redactingHandler) WithGroup(name string) slog.Handler {
	return &redactingHandler{inner: h.inner.WithGroup(name), sink: h.sink, hide: h.hide}
}

// ownRequestArgv is the client's request as this process received it from
// the daemon: os.Args = [self, ARGV0, -config, PATH, ARGV1...].
func ownRequestArgv() []string {
	if len(os.Args) < 4 || os.Args[2] != "-config" {
		return nil
	}
	return append([]string{os.Args[1]}, os.Args[4:]...)
}

// fullArgv reads the service-only file(s): ref -> argv. An error names the
// file and why (a caller that is not the service cannot read it).
func fullArgv(cfg *Config) (map[string][]string, error) {
	out := map[string][]string{}
	base := argvFile(cfg)
	for i := cfg.LogKeep; i >= 0; i-- {
		path := base
		if i > 0 {
			path = fmt.Sprintf("%s.%d", base, i)
		}
		data, err := os.ReadFile(path)
		if os.IsNotExist(err) {
			continue
		}
		if err != nil {
			return nil, fmt.Errorf("full command lines are in %s, readable by the service only: %w", path, err)
		}
		for _, line := range strings.Split(string(data), "\n") {
			var rec struct {
				Ref  string   `json:"ref"`
				Argv []string `json:"argv"`
			}
			if json.Unmarshal([]byte(line), &rec) == nil && rec.Ref != "" {
				out[rec.Ref] = rec.Argv
			}
		}
	}
	return out, nil
}

// recordArgv returns a record's command line: the full list when it is
// known (an old record holds it inline, a new one by ref in full), else nil;
// and the redacted object.
func recordArgv(r auditRecord, key string, full map[string][]string) ([]string, map[string]any) {
	switch v := r.fields[key].(type) {
	case []any:
		var words []string
		for _, a := range v {
			words = append(words, fmt.Sprint(a))
		}
		return words, nil
	case map[string]any:
		ref, _ := v["ref"].(string)
		return full[ref], v
	}
	return nil, nil
}

// shownCommand is explain's command line: command, project and argument
// count; with full every argument, each cut at argvLimit.
func shownCommand(words []string, obj map[string]any, full bool) string {
	if full && words != nil {
		return command(words, true)
	}
	if words != nil {
		return command(words, false)
	}
	if obj == nil {
		return ""
	}
	out := fmt.Sprint(obj["command"])
	if p, ok := obj["project"].(string); ok {
		out += " -project " + p
	}
	return fmt.Sprintf("%s (%v arguments; -full-argv shows them)", out, obj["args"])
}

// freeText names the record fields that carry free text (messages, errors,
// a tool's output line): the only fields the secret redaction touches. The
// engine's own fields (component, op, project, snapshot, ticket, ...) are
// identifiers and never rewritten, so an argument equal to one of their
// words cannot mangle them.
var freeText = map[string]bool{"msg": true, "error": true, "line": true, "verify_last_line": true, "after": true, "reason": true, "cause": true}

// redactFreeText replaces secrets in the free-text fields of a decoded
// record (decoded: an argument with a quote is stored escaped and would
// never match in the raw line).
func redactFreeText(fields map[string]any, hide *strings.Replacer) {
	for k, v := range fields {
		if freeText[k] {
			fields[k] = redactValue(v, hide)
		}
	}
}

// engineLogLine reports a line of the engine's own text log (slog text
// format): its free text was redacted when it was written, its other fields
// are identifiers.
func engineLogLine(line string) bool {
	return strings.HasPrefix(line, "time=") && strings.Contains(line, " component="+componentName+" ")
}

// redactValue replaces secrets in every string of a decoded JSON value.
func redactValue(v any, hide *strings.Replacer) any {
	switch v := v.(type) {
	case string:
		return hide.Replace(v)
	case []any:
		for i := range v {
			v[i] = redactValue(v[i], hide)
		}
	case map[string]any:
		for k := range v {
			v[k] = redactValue(v[k], hide)
		}
	}
	return v
}

// clientClip bounds a client string quoted in an engine message.
const clientClip = 64

func clipClient(s string) string {
	if len(s) <= clientClip {
		return s
	}
	return fmt.Sprintf("%s...(%d more bytes)", cutUTF8(s, clientClip), len(s)-len(cutUTF8(s, clientClip)))
}

// cutUTF8 returns the longest prefix of s of at most n bytes that ends on a
// rune boundary; invalid sequences in s become U+FFFD first.
func cutUTF8(s string, n int) string {
	s = strings.ToValidUTF8(s, "\uFFFD")
	if len(s) <= n {
		return s
	}
	for n > 0 && !utf8.RuneStart(s[n]) {
		n--
	}
	return s[:n]
}

// peerUIDEnv carries the requesting peer's uid into a request process.
const peerUIDEnv = "BUILD_SNAPSHOTTER_PEER_UID"

// flagValue returns the value of -name (or --name, or -name=value) in args,
// "" when absent. args are read as flags up to "--" or the first non-flag
// argument; a flag's value is the argument after it, never itself read as a
// flag name (so in "-op event -event X" the lookup of "event" is "X", not
// the "-event" that follows -op's value).
func flagValue(args []string, name string) string {
	return parseFlags(args)[name]
}

// parseFlags reads the leading flags of a request's arguments (after the
// command) into name -> value. A flag that some request schema declares
// boolean takes no value (its entry is ""); any other flag takes the next
// argument, unless that argument is itself a flag (an operator's boolean the
// schemas do not know).
func parseFlags(args []string) map[string]string {
	out := map[string]string{}
	for i := 0; i < len(args); i++ {
		arg := args[i]
		if arg == "--" || !strings.HasPrefix(arg, "-") || arg == "-" {
			break
		}
		name := strings.TrimPrefix(strings.TrimPrefix(arg, "-"), "-")
		if n, v, ok := strings.Cut(name, "="); ok {
			out[n] = v
			continue
		}
		if !schemaBool(name) && i+1 < len(args) && (schemaValue(name) || !strings.HasPrefix(args[i+1], "-")) {
			out[name] = args[i+1]
			i++
			continue
		}
		out[name] = ""
	}
	return out
}

func schemaBool(name string) bool {
	for _, s := range requestSchemas {
		if slices.Contains(s.bools, name) {
			return true
		}
	}
	return false
}

func schemaValue(name string) bool {
	for _, s := range requestSchemas {
		if _, ok := s.values[name]; ok {
			return true
		}
	}
	return false
}
