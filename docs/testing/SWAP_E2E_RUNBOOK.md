# Swap e2e test runbook (operator agents)

Audience: any agent or model, including small ones. You run fixed commands, copy results into a fixed table, and stop. You do not edit code, workflows or configs. Fixes go to a frontier-model session (section 7).

## 1. Rules

1. Run only the commands in this file, in order. Copy them exactly; replace only values in `<ANGLE_BRACKETS>`.
2. Never edit files other than `docs/testing/swap-e2e-results.md`, never push to `master`, never delete anything, never rerun a job more than once per section 5.
3. Read every command's output before the next step. If a command prints an error not listed here, stop and escalate (section 7).
4. One run = one row per pair and scenario. Never mark PASS without the log line quoted in section 4.
5. Times are UTC. Record the commit SHA you tested.

## 2. Prerequisites (check once per session)

```bash
gh auth status                                   # must show "Logged in"
gh api repos/usexfg/fuego-suite --jq .full_name  # must print usexfg/fuego-suite
```
If either fails: stop, escalate "no GitHub access".

## 3. Level 1: transport gates (exist today)

These check that each counterparty chain client talks to a real local node. They run in `.github/workflows/check.yml` on every push to `master`.

| Job name (exact) | Chain |
|---|---|
| `UTXO transport gate (btc regtest)` | BTC |
| `UTXO transport gate (ltc regtest)` | LTC |
| `UTXO transport gate (bch regtest)` | BCH |
| `EVM transport gate (anvil)` | every EVM pair (one anvil) |
| `SOL transport gate (solana-test-validator)` | SOL |

Step 3.1, find the commit under test:
```bash
SHA=$(gh api repos/usexfg/fuego-suite/commits/master --jq .sha); echo $SHA
```
Step 3.2, read gate results:
```bash
gh api "repos/usexfg/fuego-suite/commits/$SHA/check-runs?per_page=100" \
  --jq '.check_runs[] | select(.name|test("transport gate")) | "\(.name)\t\(.status)\t\(.conclusion)\t\(.id)"'
```
- `completed success` -> PASS.
- `in_progress` or `queued` -> wait 10 minutes, repeat 3.2 (at most 6 times, then escalate "gate stuck").
- `completed failure` -> go to section 5 with that job id.
- `completed cancelled` -> section 5, step 5.3 (one rerun).

## 4. Level 2: full swaps (`.github/workflows/swap-e2e.yml`)

Available once branch `claude/swap-e2e-harness` is merged; until then run it on that branch (`REF=claude/swap-e2e-harness`), afterwards `REF=master`. If the file does not exist on `REF`, record "harness not available" and stop.

Contract the workflow follows (escalate if it does not):
- input `pairs`: `all` or a comma list of catalog names (e.g. `BTC,LTC,ETH`);
- one job per pair named `swap e2e (<PAIR>)`;
- each job prints exactly one line per scenario: `RESULT <PAIR> <SCENARIO> PASS|FAIL <reason>`, scenarios `complete`, `refund`, `timelock-order`;
- artifact `swap-e2e-<PAIR>-logs` holds daemon, swapd and chain-node logs.

Step 4.1, start a run:
```bash
REF=<REF>
gh api -X POST repos/usexfg/fuego-suite/actions/workflows/swap-e2e.yml/dispatches -f ref=$REF -f inputs[pairs]=all
sleep 30
RUN=$(gh api "repos/usexfg/fuego-suite/actions/workflows/swap-e2e.yml/runs?branch=$REF&per_page=1" --jq '.workflow_runs[0].id'); echo $RUN
```
Step 4.2, wait for completion (check every 10 minutes, at most 12 times, then escalate "run stuck"):
```bash
gh api repos/usexfg/fuego-suite/actions/runs/$RUN --jq '"\(.status) \(.conclusion) \(.head_sha)"'
```
Step 4.3, collect every result line:
```bash
for J in $(gh api "repos/usexfg/fuego-suite/actions/runs/$RUN/jobs?per_page=100" --jq '.jobs[].id'); do
  gh api repos/usexfg/fuego-suite/actions/jobs/$J/logs | grep -oE 'RESULT [A-Z0-9_]+ (complete|refund|timelock-order) (PASS|FAIL).*'
done | sort -u
```
Each line becomes one table row (section 6). A job with no `RESULT` lines: record `FAIL no-result` for its three scenarios and go to section 5.

## 5. On a failure

5.1, get the first error lines of the failed job:
```bash
gh api repos/usexfg/fuego-suite/actions/jobs/<JOB_ID>/logs | sed 's/^[0-9TZ:.-]* //' \
  | grep -m 20 -E 'error|Error|FAILED|RESULT .* FAIL|panic|Assertion'
```
5.2, classify with the first match in this list:
| If the log contains | Class | Action |
|---|---|---|
| `curl`, `Could not resolve`, `429`, `rate limit`, `SHA-256 mismatch`, `download` | INFRA | 5.3 once; still failing -> escalate |
| `The operation was canceled`, `exceeded the maximum execution time` | INFRA | 5.3 once |
| `orderId uses the reserved pool prefix` | KNOWN (fixed in PR #86) | escalate only if commit is after cd8683e3 |
| anything else | PRODUCT | do not rerun; escalate |

5.3, rerun failed jobs once:
```bash
gh api -X POST repos/usexfg/fuego-suite/actions/runs/<RUN_ID>/rerun-failed-jobs
```
Then repeat 3.2 or 4.2. Record both attempts in the notes column.

## 6. Recording results

Append to `docs/testing/swap-e2e-results.md` (create it with this header if missing), commit on a branch named `test-results/<YYYY-MM-DD>`, push that branch only:

```
| Date (UTC) | Commit | Level | Pair | Scenario | Result | Class | Job id | Notes |
|---|---|---|---|---|---|---|---|---|
```
Row example: `| 2026-12-01 | cd8683e3 | 2 | BTC | refund | FAIL | PRODUCT | 1234567 | refund tx not seen after 30 blocks |`
Level 1 rows use Scenario `transport`.

```bash
git checkout -b test-results/<YYYY-MM-DD> origin/master
# edit docs/testing/swap-e2e-results.md
git add docs/testing/swap-e2e-results.md
git commit -m "Swap e2e results <YYYY-MM-DD> at <SHA8>"
git push -u origin test-results/<YYYY-MM-DD>
```

## 7. Escalation (hand-off to a frontier model)

Stop and post this block, filled in, as your final answer. Do not try to fix anything.
```
ESCALATION
commit: <SHA>
run: <RUN_ID>  job: <JOB_ID>  job name: <exact name>
pair / scenario: <PAIR> / <SCENARIO or transport>
class: PRODUCT | INFRA-after-rerun | harness-missing | contract-mismatch | access
first error lines (verbatim, max 20):
<paste>
results branch: test-results/<YYYY-MM-DD>
```
