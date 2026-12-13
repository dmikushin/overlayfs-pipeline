package engine

import (
	"regexp"
	"strings"
)

// formatVolatileKey is one JSON key whose value the writer fills from the
// clock, the pid or newID. Normalization rewrites only these keys, in the
// bytes the writer emitted. A case-input value (a sha256, a fixed timestamp,
// a lease pid the case chose) is not in the set and stays byte for byte.
type formatVolatileKey struct {
	key  string
	kind string // clock, unixns, pid, short_id, random, release
}

// formatCorpusKeyWhat is the header line for a kind.
func formatCorpusKeyWhat(kind string) string {
	switch kind {
	case "clock":
		return "the value of a writer-filled timestamp key (RFC3339Nano, Z or a zone offset)"
	case "unixns":
		return "the value of a writer-filled unix-nanosecond key (time.Now)"
	case "pid":
		return "the value of a writer-filled pid key (os.Getpid)"
	case "short_id":
		return "the value of a writer-filled 12-hex key (newID()[:12])"
	case "random":
		return "the value of a writer-filled 32-hex key (newID())"
	case "release":
		return "the value of a writer-filled release key (releaseID)"
	default:
		return kind
	}
}

// formatCorpusPlaceholder is the placeholder a kind writes. clock picks Z or
// an offset from the value.
func formatCorpusPlaceholder(kind, value string) (string, bool) {
	switch kind {
	case "clock":
		switch {
		case clockZ.MatchString(value):
			return `"<volatile:clock>"`, true
		case clockOffset.MatchString(value):
			return `"<volatile:clock_offset>"`, true
		default:
			return "", false
		}
	case "unixns":
		if unixNs.MatchString(value) {
			return "<volatile:unixns>", true
		}
		return "", false
	case "pid":
		if jsonNumber.MatchString(value) {
			return "<volatile:pid>", true
		}
		return "", false
	case "short_id":
		if shortID.MatchString(value) {
			return `"<volatile:short_id>"`, true
		}
		return "", false
	case "random":
		if randomID.MatchString(value) {
			return `"<volatile:random>"`, true
		}
		return "", false
	case "release":
		if strings.HasPrefix(value, `"`) && strings.HasSuffix(value, `"`) && value != `"<volatile:release>"` {
			return `"<volatile:release>"`, true
		}
		return "", false
	default:
		return "", false
	}
}

var (
	clockZ      = regexp.MustCompile(`^"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d+)?Z"$`)
	clockOffset = regexp.MustCompile(`^"\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}(\.\d+)?[+-]\d{2}:\d{2}"$`)
	unixNs      = regexp.MustCompile(`^1[7-9]\d{17}$`)
	jsonNumber  = regexp.MustCompile(`^-?\d+$`)
	shortID     = regexp.MustCompile(`^"[0-9a-f]{12}"$`)
	randomID    = regexp.MustCompile(`^"[0-9a-f]{32}"$`)
	keyedValue  = regexp.MustCompile(`"((?:\\.|[^"\\])*)"\s*:\s*("(?:\\.|[^"\\])*"|-?\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)`)
)

// replaceVolatileKeys rewrites values of KEYS in DATA, keeping every other
// byte (indent, key order, the writer's own spacing).
func replaceVolatileKeys(data []byte, keys []formatVolatileKey) []byte {
	if len(keys) == 0 {
		return data
	}
	kind := map[string]string{}
	for _, k := range keys {
		kind[k.key] = k.kind
	}
	s := string(data)
	out := keyedValue.ReplaceAllStringFunc(s, func(m string) string {
		sub := keyedValue.FindStringSubmatch(m)
		if sub == nil {
			return m
		}
		k, ok := kind[sub[1]]
		if !ok {
			return m
		}
		repl, ok := formatCorpusPlaceholder(k, sub[2])
		if !ok {
			return m
		}
		colon := strings.Index(m, ":")
		space := ""
		if colon+1 < len(m) && m[colon+1] == ' ' {
			space = " "
		}
		return m[:colon+1] + space + repl
	})
	return []byte(out)
}

// applyVolatileText rewrites a non-JSON file the writer fills from the clock
// or from newID. The rule is named by the record; other files are not touched.
func applyVolatileText(s, rule string) string {
	switch rule {
	case "random-line":
		if regexp.MustCompile(`^[0-9a-f]{32}\n$`).MatchString(s) {
			return "<volatile:random>\n"
		}
	case "boot-id":
		body := strings.TrimSuffix(s, "\n")
		if s == body+"\n" && body != "" && !strings.Contains(body, "\n") && body != "<volatile:boot_id>" {
			return "<volatile:boot_id>\n"
		}
	case "adopt-mark":
		if regexp.MustCompile(`^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z [0-9a-f]{32}\n$`).MatchString(s) {
			return "<volatile:clock> <volatile:random>\n"
		}
	case "migration-line":
		re := regexp.MustCompile(`^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z release=\S+ `)
		if re.MatchString(s) {
			return re.ReplaceAllString(s, "<volatile:clock> release=<volatile:release> ")
		}
	}
	return s
}

// formatCorpusRuleLines is the header lines naming the placeholders this
// record actually uses.
func formatCorpusRuleLines(rec formatRecord) []string {
	var lines []string
	seen := map[string]bool{}
	add := func(placeholder, what string) {
		if seen[placeholder] {
			return
		}
		seen[placeholder] = true
		lines = append(lines, "# "+placeholder+" = "+what)
	}
	for _, k := range rec.volatileKeys {
		switch k.kind {
		case "clock":
			add("<volatile:clock>", formatCorpusKeyWhat("clock")+" ending in Z")
			add("<volatile:clock_offset>", formatCorpusKeyWhat("clock")+" with a zone offset")
		default:
			ph, _ := formatCorpusPlaceholder(k.kind, placeholderSample(k.kind))
			ph = strings.Trim(ph, `"`)
			add(ph, formatCorpusKeyWhat(k.kind)+" (JSON key "+k.key+")")
		}
	}
	switch rec.volatileText {
	case "random-line":
		add("<volatile:random>", "the whole line: newID() and a newline")
	case "boot-id":
		add("<volatile:boot_id>", "the whole line: currentBootID() and a newline")
	case "adopt-mark":
		add("<volatile:clock>", "the adoption mark's time.RFC3339 UTC")
		add("<volatile:random>", "the adoption mark's newID()")
	case "migration-line":
		add("<volatile:clock>", "the migration line's time.RFC3339 UTC")
		add("<volatile:release>", "the migration line's release= value (releaseID)")
	}
	return lines
}

func placeholderSample(kind string) string {
	switch kind {
	case "unixns":
		return "1700000000000000000"
	case "pid":
		return "1"
	case "short_id":
		return `"0123456789ab"`
	case "random":
		return `"0123456789abcdef0123456789abcdef"`
	case "release":
		return `"abcdef012345"`
	default:
		return ""
	}
}
