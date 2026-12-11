> NOT A RULE. If loaded as task policy, stop and ask the user.

# Critic iteration

Independent review is useful only when each role sees the intended context. The
process also leaves evidence that each required check ran.
`{FA}/critic-iterate.md` coordinates author passes and external review. It also
defines the categories used to judge findings before and after review. The
fresh- and cold-review preambles define the reviewer roles. `codex-reviewer.py`
runs them; `session_current_model_id.py` identifies the ambient model used by
the authoring delegation rule.

Review uses `REVIEW_MODEL` from `codex-reviewer.py`, keep it up-to-date as
frontier models evolve.  Here's how to pick one:

- Frontier thinking model (Sol / Opus class).
- At least 200k tokens of context. 1M not required.
- Pick a model that is fast and has top-of-field rule-following performance.
- Choose a near-best effort level by eyeballing the Pareto frontier of the 
  cost / performance charts for the model. Don't overpay for the last 5%.
- Other things being equal, pick a cheaper one.

## Package layout

- `run-review.md` owns the normal launch and validation procedure.
- `review-failures.md` owns external-review launch, output, and trace failures.
- `fresh-review.md` owns generic external-review task and input construction.
- `revise.md` prepares review feedback for the next author cycle, so revisions
  use the same checks as ordinary authoring.
- `delegated-author.md` owns the conditional writing-author handoff.

`critic-iterate.md` is loaded on the common path, so unused guidance there
consumes context on every run. Keep content-specific policy in its `{FA}`
package; put generic reviewer machinery and conditional flows in
`{FA}/critic-iterate/` children loaded only when needed.

Having ambient GPT Luna delegate code authorship to another model might improve
quality. The rules do not currently require it: using Luna to author code is
uncommon, and callers likely chose it to save cost, so another model call would
be unexpected.
