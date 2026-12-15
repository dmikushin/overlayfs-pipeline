//go:build recorder

package engine

import (
	"context"
	"fmt"
	"strings"
	"testing"
)

type recorderSnapshots map[string]Info

func (r recorderSnapshots) Stat(_ context.Context, key string) (Info, error) {
	info, ok := r[key]
	if !ok {
		return Info{}, errNotFound
	}
	return info, nil
}
func (r recorderSnapshots) Usage(context.Context, string) (Usage, error) { return Usage{}, nil }
func (r recorderSnapshots) Mounts(context.Context, string) ([]Mount, error) { return nil, nil }
func (r recorderSnapshots) Prepare(context.Context, string, string, ...Opt) ([]Mount, error) { return nil, nil }
func (r recorderSnapshots) View(context.Context, string, string, ...Opt) ([]Mount, error) { return nil, nil }
func (r recorderSnapshots) Commit(context.Context, string, string, ...Opt) error { return nil }
func (r recorderSnapshots) Remove(context.Context, string) error { return nil }
func (r recorderSnapshots) Walk(context.Context, WalkFunc, ...string) error { return nil }
func (r recorderSnapshots) Close() error { return nil }

func TestRunGoRecorder(t *testing.T) {
	for _, name := range []string{"build-id", "flat-id", "build-0123456789abcdef0123456789abcdef", strings.Repeat("a", 202)} {
		err := checkName("snapshot name", name)
		fmt.Printf("name=%q exit=%d err=%v\n", name, exitCode(err), err)
	}

	ctx := context.Background()
	store := recorderSnapshots{
		"root": {Name: "root", Kind: KindCommitted},
		"child": {Name: "child", Parent: "root", Kind: KindCommitted},
		"active": {Name: "active", Kind: KindActive},
		"flat-child": {Name: "flat-child", Kind: KindCommitted},
		"flat-root": {Name: "flat-root", Parent: "root", Kind: KindCommitted},
	}
	for _, item := range []struct {
		tag string
		parent string
		depth int
	}{{"empty", "", 2}, {"deep", "child", 2}, {"not-committed", "active", 2}, {"flat", "child", 2}, {"flat-depth-1", "child", 1}, {"bad-flat", "root", 2}} {
		physical, parent, compact, err := resolveBuild(ctx, &Config{CheckpointDepth: item.depth}, store, buildOptions{name: "next", parent: item.parent})
		fmt.Printf("resolve=%s physical=%q parent=%q compact=%t exit=%d err=%v\n", item.tag, physical, parent, compact, exitCode(err), err)
	}
}
