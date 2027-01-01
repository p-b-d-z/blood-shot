# BloodShot lint debt and policy review plan

Generated from `tools/blood-lint/debt.json` for Blood 0.0.30. Report with `npm run blood:lint:debt`; refresh only after review with `npm run blood:lint:update-debt`.

## Current inventory

Total baseline: 0 findings (0 blocking, 0 waived, 0 advisory).

No open debt. Keep the advisory lane and zero baseline active so any new style finding appears in `--advisory` and `--debt` without turning `blood:lint` into a style blocker. Run the debt pass at least quarterly and on every Blood toolchain upgrade; next scheduled review 2027-06-30 or Blood 0.0.30 upgrade review.

## Review cadence and triggers

- Review `tools/blood-lint/policy.json` on every Blood toolchain upgrade. Policy validation fails when `review.reviewed_for_version` does not match the canonical pin, when `review.review_by` is past, or when an advisory/waiver entry lacks justification metadata.
- Run the debt pass at least quarterly and after major feature merges. Keep `npm run blood:lint:debt` in the validation gate as a ratchet so totals cannot grow silently.
- Do not re-enable or expand flat `allow` entries. New existing debt that must wait needs a justified waiver with reason, owner, priority, scope, `max_count` and review trigger; new style findings stay in the advisory lane and appear in the debt delta.
- Next policy review date: 2027-06-30, or immediately after the next Blood pin review. Next scheduled debt pass: see the plan above.
