#!/bin/zsh
# Rerun a GitHub Actions run's failed jobs while GitHub cancels them for lack
# of hosted macOS runners.
#
#   scripts/ci-rerun.sh <run-id> [max-reruns]    (default 48: about a day)
#
# Waits for the run and exits 0 once it is green. Reruns its failed jobs only
# while every cancelled job says "not acquired by Runner" and every failed job
# is a launch smoke that found no universal bundle to download (the knock-on
# of a cancelled build); anything else exits 1 and names the jobs. Out of
# reruns exits 2. Works on push, dispatched and tag release runs alike.
REPO=MichaelJSr/xemu-macos

usage() { print -u2 "usage: ci-rerun.sh <run-id> [max-reruns]"; exit 2 }
[[ $1 == (-h|--help) ]] && { sed -n '2,11p' ${0:A} | sed 's/^# \{0,1\}//'; exit 0 }
[[ $1 == <-> ]] || usage
rid=$1 max=${2:-48}
[[ $max == <-> ]] || usage

notes() { gh api repos/$REPO/check-runs/$1/annotations -q '.[].message' 2>/dev/null }
jobs_with() {
  gh run view $rid --repo $REPO --json jobs \
    -q ".jobs[] | select(.conclusion==\"$1\") | \"\\(.databaseId) \\(.name)\""
}

for (( i = 0; i <= max; i++ )); do
  gh run watch $rid --repo $REPO --interval 60 >/dev/null 2>&1
  read concl att <<< "$(gh run view $rid --repo $REPO --json conclusion,attempt -q '"\(.conclusion) \(.attempt)"')"
  print "$(date -u +%H:%M) attempt $att: ${concl:-unknown}"
  [[ $concl == success ]] && exit 0
  real=() seen=0
  # zsh runs a pipeline's last command in this shell, so real and seen stick.
  jobs_with failure | while read id name; do
    (( seen++ ))
    notes $id | grep -q 'Artifact not found for name: xemu-macos-universal' || real+=("$name")
  done
  jobs_with cancelled | while read id name; do
    (( seen++ ))
    notes $id | grep -q 'not acquired by Runner' || real+=("$name (cancelled)")
  done
  if (( $#real )) || [[ -n $concl && $seen == 0 ]]; then
    print -u2 "ci-rerun: run $rid ended ${concl:-unknown}, not for lack of runners:"
    print -u2 -l "  "${^real}
    exit 1
  fi
  (( i == max )) && break
  gh run rerun $rid --repo $REPO --failed && print "$(date -u +%H:%M) rerun requested"
  sleep 60
done
print -u2 "ci-rerun: run $rid still not green after $max reruns"
exit 2
