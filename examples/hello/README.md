# Hello from a bwrap workspace

[`overlayfs-pipeline.yml`](overlayfs-pipeline.yml) is the project file that `build-snapshotter up` reads, not a Docker Compose file. `up` registers the project's source; the Python launcher subsequently requests a workspace and starts the command in bwrap at the top-level `path:`. The service does not build or verify commits. The example runs standard CMake and Ninja inside the sandbox and disables external networking there. The example's repository-local `pre-commit` hook runs on `git commit`; publishing is not part of the demo.

## Run

Use a **disposable** overlayfs-pipeline service built from this checkout, with folders enabled, `/dev/shm/pipeline-example-hello` listed as a prefix in the service's `project_paths`, and permission to connect to its control socket. Set `BUILD_SNAPSHOTTER_CONTROL` to that instance's socket before running these commands. The client `build-snapshotter` must be on `PATH`, and the bwrap Python module must be installed or located via `BWRAP_PYTHON`. The build needs `cmake`, `ninja` and a C compiler.

From the repository root, copy the example into its own Git repository (use a new destination):

```sh
PIPELINE=$PWD
mkdir "$HOME/pipeline-example-hello" &&
  cp -R examples/hello/. "$HOME/pipeline-example-hello/" &&
  cd "$HOME/pipeline-example-hello" &&
  git init -b main &&
  git add . &&
  git -c user.name=Example -c user.email=example@localhost commit -m 'Initial example' &&
  build-snapshotter up -f overlayfs-pipeline.yml --source .
```

Run CMake inside the workspace and print the executable's output:

```sh
python3 "$PIPELINE/deploy/agent_sandbox.py" --project example-hello --name hello-demo -- \
  sh -ec 'pwd; git status --short; cmake -S . -B build -G Ninja; cmake --build build; ./build/hello; printf "%s\n" "Saved in hello-demo" > build/demo-marker'
```

The program prints `Hello from the workspace!`. The launcher gives back its lease when the command exits, but the folder remains.

## Run the Git hook on commit

Reopen the same folder and make a small change:

```sh
python3 "$PIPELINE/deploy/agent_sandbox.py" --project example-hello --name hello-demo -- \
  sh -ec 'printf "\n/* Demo change */\n" >> hello.c; git add hello.c; git -c core.hooksPath=.githooks -c user.name=Example -c user.email=example@localhost commit -m "Demo change"'
```

Git calls the repository's [pre-commit hook](.githooks/pre-commit), which prints `hello: checking the CMake project before commit` and runs CMake and CTest. A failed test prevents the commit. The hook checks the working tree in this demo; make the change and stage it in full. The workspace service does not install or invoke this hook. No push is involved.

## Reopen and clean up

The marker is absent from the source checkout but still exists in the workspace. Run the executable again without rebuilding:

```sh
test ! -e build/demo-marker &&
  python3 "$PIPELINE/deploy/agent_sandbox.py" --project example-hello --name hello-demo --release -- \
    sh -ec 'cat build/demo-marker; ./build/hello'
```

`--release` discards the demo workspace, including its demo commit. To remove the demo project itself, have the operator run `build-snapshotter down -config "$DEMO_CONFIG" -project example-hello -purge` as the disposable service user, where `DEMO_CONFIG` is that instance's config file. The client socket does not allow `-purge`.
