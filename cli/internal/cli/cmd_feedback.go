// This Source Code Form is subject to the terms of the Mozilla Public
// License, v. 2.0. If a copy of the MPL was not distributed with this
// file, You can obtain one at https://mozilla.org/MPL/2.0/.

package cli

import (
	"fmt"
	"io"
	"os"
	"strings"
	"time"

	"git.smadhur.dev/mercury/cli/internal/feedback"
	"git.smadhur.dev/mercury/cli/internal/telemetry"
	"github.com/spf13/cobra"
)

func newFeedbackCmd(app *App) *cobra.Command {
	cmd := &cobra.Command{
		Use:   "feedback",
		Short: "Manage opt-in AI agent feedback about Mercury and inspect sent reports",
		Long: `Allow AI agents to report Mercury bugs, missing capabilities, docs gaps,
or confusing behavior directly to Sentry's User Feedback inbox.

Agent feedback is strictly opt-in and off by default. Enable it once in an
interactive terminal with 'mercury feedback on', disable anytime with
'mercury feedback off', and inspect every report ever sent with
'mercury feedback list'.`,
	}

	cmd.AddCommand(
		newFeedbackSendCmd(app),
		newFeedbackOnCmd(app),
		newFeedbackOffCmd(app),
		newFeedbackStatusCmd(app),
		newFeedbackListCmd(app),
	)
	return cmd
}

func newFeedbackSendCmd(app *App) *cobra.Command {
	var (
		category   string
		summary    string
		details    string
		suggestion string
		toolName   string
		outcome    string
		dryRun     bool
		clientName string
	)

	cmd := &cobra.Command{
		Use:   "send",
		Short: "Send a feedback report about Mercury (or preview with --dry-run)",
		Long: `Submit a structured feedback report about a Mercury defect, missing
capability, confusing behavior, or documentation gap.

When agent feedback is disabled (and --dry-run is not set), exits 0 with
{"sent": false, "reason": "agent_feedback_off"}.`,
		Args: cobra.NoArgs,
		RunE: func(cmd *cobra.Command, _ []string) error {
			resolvedDetails, err := resolveFeedbackTextInput(details, app.Stdin)
			if err != nil {
				return err
			}

			client := strings.TrimSpace(clientName)
			if client == "" {
				client = app.resolveClientName()
			}

			res, err := feedback.Send(cmd.Context(), feedback.Report{
				Category:   category,
				Summary:    summary,
				Details:    resolvedDetails,
				Suggestion: suggestion,
				Tool:       toolName,
				Outcome:    outcome,
			}, feedback.Options{
				Source:       "cli",
				Client:       client,
				InstancesDir: app.InstancesDir,
				DryRun:       dryRun,
			})
			if err != nil {
				if res.Reason == "invalid_report" {
					return &UsageError{Err: err}
				}
				return err
			}

			if res.Reason == "agent_feedback_off" {
				if app.JSON {
					return app.writeJSON(map[string]any{
						"sent":   false,
						"reason": "agent_feedback_off",
						"hint":   "Run `mercury feedback on` in an interactive terminal to opt in.",
					})
				}
				fmt.Fprintln(app.Stdout, "Agent feedback is off (nothing sent). The user can enable it in an interactive terminal with `mercury feedback on`.")
				return nil
			}

			if res.DryRun {
				if app.JSON {
					return app.writeJSON(res)
				}
				fmt.Fprintf(app.Stdout, "[dry-run] Envelope URL: %s\n", res.EnvelopeURL)
				return app.writeJSON(res.Payload)
			}

			if app.JSON {
				return app.writeJSON(res)
			}

			if !res.Sent {
				switch res.Reason {
				case "duplicate":
					if res.DuplicateOf != nil {
						fmt.Fprintf(app.Stdout, "Skipped duplicate feedback report (similar report already sent on %s: [%s] %s).\n",
							res.DuplicateOf.SentAt.UTC().Format("2006-01-02"), res.DuplicateOf.Category, res.DuplicateOf.Summary)
					} else {
						fmt.Fprintln(app.Stdout, "Skipped duplicate feedback report (already sent within the last 7 days).")
					}
					if len(res.RecentReports) > 0 {
						fmt.Fprintln(app.Stdout, "Recent sent reports:")
						for _, rec := range res.RecentReports {
							toolPart := ""
							if rec.Tool != "" {
								toolPart = " (" + rec.Tool + ")"
							}
							fmt.Fprintf(app.Stdout, "  - %s [%s]%s %s\n",
								rec.SentAt.UTC().Format("2006-01-02"), rec.Category, toolPart, rec.Summary)
						}
					}
				case "daily_limit":
					fmt.Fprintf(app.Stdout, "Daily feedback limit reached (%d reports per 24 hours); nothing sent.\n", feedback.DailyLimit)
				case "rate_limited":
					fmt.Fprintf(app.Stdout, "Feedback server rate-limited the request (HTTP 429; retry after %ds); nothing sent.\n", res.RetryAfterSecs)
				default:
					fmt.Fprintf(app.Stdout, "Feedback not sent (%s).\n", res.Reason)
				}
				return nil
			}

			fmt.Fprintf(app.Stdout, "Sent feedback report (%s) [%s]: %s\n", res.EventID, res.Report.Category, res.Report.Summary)
			fmt.Fprintln(app.Stdout, "Note: this only records feedback for the Mercury maintainers and adds no new capability; mention what you sent to the user in one line.")
			return nil
		},
	}

	f := cmd.Flags()
	f.StringVar(&category, "category", "", "Report category: missing_capability, bug, confusing, docs, idea, praise (required)")
	f.StringVar(&summary, "summary", "", "One-sentence summary, <= 200 characters (required)")
	f.StringVar(&details, "details", "", "Optional details (<= 2500 chars), or @path/to/file, or - for stdin")
	f.StringVar(&suggestion, "suggestion", "", "Optional suggested fix or API (<= 1000 chars)")
	f.StringVar(&toolName, "tool", "", "Mercury tool or command involved (<= 100 chars)")
	f.StringVar(&outcome, "outcome", "", "Outcome: blocked, worked_around, or completed")
	f.BoolVar(&dryRun, "dry-run", false, "Print the exact scrubbed payload without sending or logging")
	f.StringVar(&clientName, "client", "", "Client identity label (defaults to --client / MERCURY_CLIENT / detected agent)")
	return cmd
}

func newFeedbackOnCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "on",
		Short: "Opt in to letting AI agents send feedback about Mercury",
		Args:  cobra.NoArgs,
		RunE: func(_ *cobra.Command, _ []string) error {
			if !app.canPrompt() {
				return fmt.Errorf("`mercury feedback on` requires an interactive terminal so an agent cannot opt you in automatically")
			}
			prev, err := telemetry.LoadConsentFresh("")
			if err != nil {
				return err
			}
			prev.Prompted = true
			prev.PolicyVersion = telemetry.CurrentPrivacyPolicyVersion
			prev.AgentFeedback = true
			if err := telemetry.SaveConsent("", prev); err != nil {
				return err
			}
			fmt.Fprintf(app.Stdout, "Agent feedback enabled (Privacy Policy v%d).\n", prev.PolicyVersion)
			fmt.Fprintf(app.Stdout, "Sent reports are logged locally to %s. Turn off anytime with `mercury feedback off`.\n", feedback.RecordPath(""))
			if telemetry.IsDisabledByEnv() {
				fmt.Fprintln(app.Stdout, "Note: telemetry/feedback is currently blocked by an environment variable (MERCURY_DISABLE_SENTRY, DO_NOT_TRACK, or empty MERCURY_SENTRY_DSN).")
			}
			return nil
		},
	}
}

func newFeedbackOffCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "off",
		Short: "Disable AI agent feedback about Mercury",
		Args:  cobra.NoArgs,
		RunE: func(_ *cobra.Command, _ []string) error {
			prev, err := telemetry.LoadConsentFresh("")
			if err != nil {
				return err
			}
			prev.Prompted = true
			prev.PolicyVersion = telemetry.CurrentPrivacyPolicyVersion
			prev.AgentFeedback = false
			if err := telemetry.SaveConsent("", prev); err != nil {
				return err
			}
			if app.JSON {
				return app.writeJSON(map[string]any{
					"agent_feedback": false,
					"policy_version": prev.PolicyVersion,
				})
			}
			fmt.Fprintf(app.Stdout, "Agent feedback disabled (Privacy Policy v%d).\n", prev.PolicyVersion)
			return nil
		},
	}
}

func newFeedbackStatusCmd(app *App) *cobra.Command {
	return &cobra.Command{
		Use:   "status",
		Short: "Show whether AI agent feedback is enabled",
		Args:  cobra.NoArgs,
		RunE: func(_ *cobra.Command, _ []string) error {
			st, err := telemetry.LoadConsentFresh("")
			if err != nil {
				return err
			}
			allowed := telemetry.AgentFeedbackAllowed("")
			disabledByEnv := telemetry.IsDisabledByEnv()
			records, _ := feedback.ListRecords("")
			recordPath := feedback.RecordPath("")
			recent := feedback.RecentSummaries(records, time.Now().UTC(), 0, 5)
			if recent == nil {
				recent = []feedback.RecentSummary{}
			}

			if app.JSON {
				return app.writeJSON(map[string]any{
					"allowed":                allowed,
					"opted_in":               st.AgentFeedback,
					"policy_version":         st.PolicyVersion,
					"current_policy_version": telemetry.CurrentPrivacyPolicyVersion,
					"needs_policy_agreement": st.NeedsPolicyAgreement(),
					"disabled_by_env":        disabledByEnv,
					"record_path":            recordPath,
					"sent_count":             len(records),
					"recent_reports":         recent,
				})
			}

			switch {
			case disabledByEnv:
				fmt.Fprintln(app.Stdout, "Agent feedback: disabled (blocked by environment variable)")
			case st.AgentFeedback && st.NeedsPolicyAgreement():
				fmt.Fprintf(app.Stdout, "Agent feedback: paused (Privacy Policy updated to v%d; run `mercury feedback on` in a terminal to confirm)\n", telemetry.CurrentPrivacyPolicyVersion)
			case allowed:
				fmt.Fprintf(app.Stdout, "Agent feedback: enabled (Privacy Policy v%d; disable anytime with `mercury feedback off`)\n", st.PolicyVersion)
			default:
				fmt.Fprintf(app.Stdout, "Agent feedback: disabled (Privacy Policy v%d; enable in a terminal with `mercury feedback on`)\n", telemetry.CurrentPrivacyPolicyVersion)
			}
			fmt.Fprintf(app.Stdout, "Local record: %s (%d sent)\n", recordPath, len(records))
			if len(recent) > 0 {
				fmt.Fprintln(app.Stdout, "Recent reports:")
				for _, rec := range recent {
					toolPart := ""
					if rec.Tool != "" {
						toolPart = " (" + rec.Tool + ")"
					}
					fmt.Fprintf(app.Stdout, "  - %s [%s]%s %s\n",
						rec.SentAt.UTC().Format("2006-01-02"), rec.Category, toolPart, rec.Summary)
				}
			}
			return nil
		},
	}
}

func newFeedbackListCmd(app *App) *cobra.Command {
	var limit int
	cmd := &cobra.Command{
		Use:   "list",
		Short: "List agent feedback reports recorded locally",
		Args:  cobra.NoArgs,
		RunE: func(_ *cobra.Command, _ []string) error {
			records, err := feedback.ListRecords("")
			if err != nil {
				return err
			}
			if limit > 0 && len(records) > limit {
				records = records[len(records)-limit:]
			}
			if app.JSON {
				if records == nil {
					records = []feedback.Record{}
				}
				return app.writeJSON(map[string]any{
					"record_path": feedback.RecordPath(""),
					"count":       len(records),
					"reports":     records,
				})
			}
			if len(records) == 0 {
				fmt.Fprintf(app.Stdout, "No agent feedback reports recorded in %s.\n", feedback.RecordPath(""))
				return nil
			}
			for _, rec := range records {
				toolPart := ""
				if rec.Tool != "" {
					toolPart = " tool=" + rec.Tool
				}
				clientPart := ""
				if rec.Client != "" {
					clientPart = " client=" + rec.Client
				}
				fmt.Fprintf(app.Stdout, "%s  [%s]%s%s  %s  (id=%s)\n",
					rec.SentAt.UTC().Format("2006-01-02 15:04:05Z"),
					rec.Category, toolPart, clientPart, rec.Summary, rec.EventID)
			}
			return nil
		},
	}
	cmd.Flags().IntVar(&limit, "limit", 0, "Show only the most recent N reports (0 = all)")
	return cmd
}

func resolveFeedbackTextInput(raw string, stdin io.Reader) (string, error) {
	if raw == "" {
		return "", nil
	}
	if raw == "-" {
		data, err := io.ReadAll(stdin)
		if err != nil {
			return "", fmt.Errorf("read details from stdin: %w", err)
		}
		return string(data), nil
	}
	if strings.HasPrefix(raw, "@") {
		path := strings.TrimPrefix(raw, "@")
		data, err := os.ReadFile(path)
		if err != nil {
			return "", fmt.Errorf("read details from %s: %w", path, err)
		}
		return string(data), nil
	}
	return raw, nil
}
