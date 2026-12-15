//go:build recorder

package engine

import (
	"fmt"
	"strings"
	"testing"
)

func TestRunGoRecorder(t *testing.T) {
	for _, name := range []string{"build-id", "flat-id", "build-0123456789abcdef0123456789abcdef", strings.Repeat("a", 202)} {
		err := checkName("snapshot name", name)
		fmt.Printf("name=%q exit=%d err=%v\n", name, exitCode(err), err)
	}
}
