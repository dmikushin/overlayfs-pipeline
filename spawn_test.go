package main

import (
	"fmt"
	"go/ast"
	"go/parser"
	"go/token"
	"os"
	"testing"
)

// spawnFiles are the sources whose child processes run on behalf of a
// client (requests, supervisors, train phases, worktree helpers, git on
// client data). Every child they start leads a session of its own, so a
// kill(0) by a project's code (or by anything it starts) never reaches the
// daemon, a supervisor or whoever started them.
var spawnFiles = []string{"daemon.go", "supervisor.go", "worktree.go", "train.go", "publication.go", "modules.go"}

// spawnExceptions: "file:function:variable" -> why that child may share its
// parent's process group. None is expected; each entry needs its reason here.
var spawnExceptions = map[string]string{}

// TestSpawnsLeadSessions checks the sources structurally, because a missing
// Setsid on an inner layer is masked at run time by the layer around it:
//   - every exec.Command / exec.CommandContext result is assigned to a
//     variable, and that variable gets SysProcAttr = &syscall.SysProcAttr{...}
//     with Setsid: true in the same function (at least once per command);
//   - every syscall.SysProcAttr literal sets Setsid: true (no later
//     assignment can drop it);
//   - every os.ProcAttr literal sets Sys (so the rule above applies to it).
func TestSpawnsLeadSessions(t *testing.T) {
	for _, problem := range spawnProblems(t, spawnFiles) {
		t.Error(problem)
	}
}

func spawnProblems(t *testing.T, files []string) []string {
	var problems []string
	fset := token.NewFileSet()
	for _, name := range files {
		file, err := parser.ParseFile(fset, name, nil, 0)
		if err != nil {
			t.Fatalf("parse %s: %v", name, err)
		}
		ast.Inspect(file, func(n ast.Node) bool {
			if lit, ok := n.(*ast.CompositeLit); ok {
				switch {
				case isSel(lit.Type, "syscall", "SysProcAttr") && !setsTrue(lit, "Setsid"):
					problems = append(problems, fmt.Sprintf("%s: syscall.SysProcAttr without Setsid: true", fset.Position(lit.Pos())))
				case isSel(lit.Type, "os", "ProcAttr") && !hasField(lit, "Sys"):
					problems = append(problems, fmt.Sprintf("%s: os.ProcAttr without Sys (no Setsid)", fset.Position(lit.Pos())))
				}
			}
			return true
		})
		for _, decl := range file.Decls {
			fn, ok := decl.(*ast.FuncDecl)
			if !ok || fn.Body == nil {
				continue
			}
			commands := map[string][]token.Pos{} // variable -> exec.Command assignments
			sessions := map[string]int{}         // variable -> SysProcAttr literals with Setsid
			assigned := map[ast.Expr]bool{}
			ast.Inspect(fn.Body, func(n ast.Node) bool {
				as, ok := n.(*ast.AssignStmt)
				if !ok {
					return true
				}
				for i, rhs := range as.Rhs {
					if i >= len(as.Lhs) {
						break
					}
					if call, ok := rhs.(*ast.CallExpr); ok && isExecCommand(call) {
						assigned[call] = true
						if id, ok := as.Lhs[i].(*ast.Ident); ok {
							commands[id.Name] = append(commands[id.Name], call.Pos())
						}
					}
					if sel, ok := as.Lhs[i].(*ast.SelectorExpr); ok && sel.Sel.Name == "SysProcAttr" {
						id, _ := sel.X.(*ast.Ident)
						lit := literal(rhs)
						switch {
						case id == nil:
							problems = append(problems, fmt.Sprintf("%s: SysProcAttr set on a non-variable", fset.Position(sel.Pos())))
						case lit == nil:
							problems = append(problems, fmt.Sprintf("%s: %s.SysProcAttr is not a syscall.SysProcAttr literal (Setsid unprovable)", fset.Position(sel.Pos()), id.Name))
						case setsTrue(lit, "Setsid"):
							sessions[id.Name]++
						}
					}
				}
				return true
			})
			ast.Inspect(fn.Body, func(n ast.Node) bool {
				if call, ok := n.(*ast.CallExpr); ok && isExecCommand(call) && !assigned[call] {
					problems = append(problems, fmt.Sprintf("%s: exec command used inline in %s; assign it and set SysProcAttr{Setsid: true}", fset.Position(call.Pos()), fn.Name.Name))
				}
				return true
			})
			for variable, calls := range commands {
				key := name + ":" + fn.Name.Name + ":" + variable
				if _, ok := spawnExceptions[key]; ok {
					continue
				}
				if sessions[variable] < len(calls) {
					problems = append(problems, fmt.Sprintf("%s: %s in %s starts a child without SysProcAttr{Setsid: true}", fset.Position(calls[0]), variable, fn.Name.Name))
				}
			}
		}
	}
	return problems
}

func isSel(e ast.Expr, pkg, name string) bool {
	sel, ok := e.(*ast.SelectorExpr)
	if !ok {
		return false
	}
	id, ok := sel.X.(*ast.Ident)
	return ok && id.Name == pkg && sel.Sel.Name == name
}

func isExecCommand(call *ast.CallExpr) bool {
	return isSel(call.Fun, "exec", "Command") || isSel(call.Fun, "exec", "CommandContext")
}

func literal(e ast.Expr) *ast.CompositeLit {
	if u, ok := e.(*ast.UnaryExpr); ok && u.Op == token.AND {
		e = u.X
	}
	lit, ok := e.(*ast.CompositeLit)
	if !ok || !isSel(lit.Type, "syscall", "SysProcAttr") {
		return nil
	}
	return lit
}

func field(lit *ast.CompositeLit, name string) ast.Expr {
	for _, elt := range lit.Elts {
		if kv, ok := elt.(*ast.KeyValueExpr); ok {
			if id, ok := kv.Key.(*ast.Ident); ok && id.Name == name {
				return kv.Value
			}
		}
	}
	return nil
}

func hasField(lit *ast.CompositeLit, name string) bool { return field(lit, name) != nil }

func setsTrue(lit *ast.CompositeLit, name string) bool {
	id, ok := field(lit, name).(*ast.Ident)
	return ok && id.Name == "true"
}

// TestSpawnCheckerCatches is the checker's own control: sources with a
// missing Setsid, an inline command and a ProcAttr without Sys are each
// reported.
func TestSpawnCheckerCatches(t *testing.T) {
	dir := t.TempDir()
	src := `package main
import ("os"; "os/exec"; "syscall")
func a() { c := exec.Command("x"); c.SysProcAttr = &syscall.SysProcAttr{Pdeathsig: syscall.SIGTERM}; _ = c.Run() }
func b() { _ = exec.Command("x").Run() }
func c() { _, _ = os.StartProcess("x", nil, &os.ProcAttr{}) }
func d() { c := exec.Command("x"); _ = c.Run() }
func ok() { c := exec.Command("x"); c.SysProcAttr = &syscall.SysProcAttr{Setsid: true}; _ = c.Run() }
`
	path := dir + "/bad.go"
	if err := os.WriteFile(path, []byte(src), 0600); err != nil {
		t.Fatal(err)
	}
	problems := spawnProblems(t, []string{path})
	// a: literal without Setsid + its command; b: inline; c: ProcAttr; d: command.
	if len(problems) != 5 {
		t.Fatalf("checker reported %d problems, want 5: %q", len(problems), problems)
	}
}
