# Sourced by the example's command inside bwrap.
demo_run() {
  role=$EXAMPLE_ROLE
  case "$role" in
    prime) demo_build; return ;;
    fresh) cp hello.c /exchange/fresh.source; return ;;
    alice) sed -i 's/ALICE_BASE/ALICE_EDIT/' hello.c ;;
    bob) sed -i 's/BOB_BASE/BOB_EDIT/' hello.c ;;
    *) return 1 ;;
  esac

  # Publish the view before either container exchanges Git commits.
  cp hello.c "/exchange/$role.source.tmp"
  mv "/exchange/$role.source.tmp" "/exchange/$role.source"
  demo_build
  git -c user.name="$role" -c user.email="$role@example.invalid" commit -m "$role edits hello.c" -- hello.c
  git rev-parse HEAD > "/exchange/$role.commit"

  # Keep the mounted views available until the operator has verified copy-up.
  while [ ! -f /exchange/publish ]; do sleep 0.1; done
  remote=/exchange/origin.git
  if [ "$role" = alice ]; then
    git push "$remote" HEAD:refs/heads/main
    touch /exchange/alice.pushed
  else
    while [ ! -f /exchange/alice.pushed ]; do sleep 0.1; done
    if LC_ALL=C git push "$remote" HEAD:refs/heads/main > /exchange/bob.push 2>&1; then
      echo 'bob: stale push unexpectedly succeeded' >&2; return 1
    fi
    grep -Eq '\[rejected\].*\((fetch first|non-fast-forward)\)' /exchange/bob.push
    git -c user.name=Bob -c user.email=bob@example.invalid pull --rebase "$remote" main
    git push "$remote" HEAD:refs/heads/main
    git rev-parse HEAD > /exchange/bob.rebased
  fi
  touch "/exchange/$role.done"

  # Bob builds again after the operator has stopped Alice: the shared cache must still answer.
  if [ "$role" = bob ]; then
    while [ ! -f /exchange/probe ]; do sleep 0.1; done
    demo_build -probe
    # Alice's commit at the same source path: only Alice's build stored its hello.c result.
    git checkout -q --detach "$(cat /exchange/alice.commit)"
    cp hello.c /exchange/bob-alice.source
    demo_build -alice
    git checkout -q -
    touch /exchange/bob.probed
  fi
}
