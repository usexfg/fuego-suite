package main

import (
	"context"
	"errors"
	"fmt"
	"strconv"
	"strings"

	tea "github.com/charmbracelet/bubbletea"
	"github.com/charmbracelet/lipgloss"
)

// The daemon's code for a sale whose wallet cannot fund both transactions.
const swapFundingNotReady = -32010

// The daemon's code for a split whose answer never came.
const swapSplitOutcomeUnknown = -32011

type splitOutcomeUnknown struct{ cause error }

func (e splitOutcomeUnknown) Error() string { return e.cause.Error() }

// Blocks until the split's outputs can be spent: the block that takes it and three more.
const splitConfirmationBlocks = 4

type swapFundingData struct {
	Status           string `json:"status"`
	XFGAmount        uint64 `json:"xfg_amount"`
	SwapID           string `json:"swap_id"`
	SpendableOutputs uint64 `json:"spendable_outputs"`
	SplitFee         uint64 `json:"split_fee"`
	WaitBlocks       uint64 `json:"wait_blocks"`
	NeededFee        uint64 `json:"needed_fee"`
	BlockSeconds     uint64 `json:"block_seconds"`
}

func (d swapFundingData) minutes(blocks uint64) uint64 {
	return (blocks*d.BlockSeconds + 59) / 60
}

func plural(word string, count uint64) string {
	if count == 1 {
		return word
	}
	return word + "s"
}

func (d swapFundingData) splitQuestion() string {
	opening := "Your XFG is not divided in a way that can fund this swap."
	if d.SpendableOutputs == 1 {
		opening = "Your XFG is in one piece."
	}
	return fmt.Sprintf("%s A swap needs two: one for the swap and one for the fee. Split it now? "+
		"This sends XFG to yourself, costs %s XFG and takes about %d %s. Type YES to split:",
		opening, formatAtomicAmount(strconv.FormatUint(d.SplitFee, 10), xfgDecimals), d.minutes(splitConfirmationBlocks),
		plural("minute", d.minutes(splitConfirmationBlocks)))
}

type swapSplitMsg struct {
	txHash string
	err    error
}

func (c *SwapDaemonClient) SplitSwapOutputs(ctx context.Context, funding swapFundingData) (string, error) {
	if err := c.verifyContext(ctx); err != nil {
		return "", err
	}
	if err := c.requireControlToken(); err != nil {
		return "", err
	}
	var response struct {
		TxHash string `json:"tx_hash"`
	}
	params := map[string]any{
		"xfg_amount": strconv.FormatUint(funding.XFGAmount, 10),
		"max_fee":    strconv.FormatUint(funding.SplitFee, 10),
		"approved":   true,
	}
	if funding.SwapID != "" {
		params["swap_id"] = funding.SwapID
	}
	err := c.call(ctx, "split_swap_outputs", params, &response, true)
	var refused *swapRPCError
	if err != nil && (!errors.As(err, &refused) || refused.Code == swapSplitOutcomeUnknown) {
		err = splitOutcomeUnknown{err}
	}
	return response.TxHash, err
}

func splitSwapOutputsCmd(client *SwapDaemonClient, funding swapFundingData) tea.Cmd {
	return func() tea.Msg {
		ctx, cancel := swapCommandContext()
		defer cancel()
		txHash, err := client.SplitSwapOutputs(ctx, funding)
		return swapSplitMsg{txHash: txHash, err: err}
	}
}

// The main menu shows no messages, so these get a screen of their own.
func (m model) showSwapNotice(lines ...string) model {
	m.swapNotice = strings.Join(lines, "\n")
	m.statusMsg = lines[0]
	for _, line := range lines {
		m.appendLog(line)
	}
	m.currentView = viewCrossSwapNotice
	return m
}

func (m model) viewSwapNotice() string {
	body := lipgloss.NewStyle().Border(lipgloss.RoundedBorder()).BorderForeground(accentDim).
		Padding(1, 2).Width(76).Align(lipgloss.Center).Render(lipgloss.NewStyle().Foreground(fg).Render(m.swapNotice))
	hint := lipgloss.NewStyle().Foreground(muted).Render("Esc/Enter/Q to return")
	return lipgloss.NewStyle().MarginTop(3).Render(lipgloss.JoinVertical(lipgloss.Center, body, hint))
}

// Turns a funding refusal into the question, the wait or the reason.
func (m model) handleSwapFundingRefusal(err error) (model, bool) {
	var refusal *swapRPCError
	if !errors.As(err, &refusal) || refusal.Code != swapFundingNotReady || refusal.Data == nil {
		return m, false
	}
	switch funding := *refusal.Data; funding.Status {
	case "needs_split":
		m.swapSplit = funding
		m.inputBuf = ""
		m.inputPrompt = funding.splitQuestion()
		m.currentView = viewCrossSwapSplitConfirm
	case "locked":
		left := funding.minutes(funding.WaitBlocks)
		m = m.showSwapNotice(fmt.Sprintf("Your XFG is still confirming, about %d %s left.", left, plural("minute", left)))
	default:
		m = m.showSwapNotice("No swap was started.", refusal.Message)
	}
	return m, true
}

func (m model) handleSwapSplitAnswer(value string) (tea.Model, tea.Cmd) {
	m.inputBuf = ""
	if value != "YES" {
		return m.showSwapNotice("Split cancelled, nothing sent."), nil
	}
	m = m.showSwapNotice("Splitting your XFG...")
	return m, splitSwapOutputsCmd(m.swapClient, m.swapSplit)
}

func (m model) handleSwapSplit(msg swapSplitMsg) (tea.Model, tea.Cmd) {
	elsewhere := m.currentView != viewMenu && m.currentView != viewCrossSwapNotice
	var refused *swapRPCError
	if !elsewhere && errors.As(msg.err, &refused) && refused.Data != nil && refused.Data.NeededFee > m.swapSplit.SplitFee {
		// The higher fee has its own YES; nothing raises it unasked.
		m.inputBuf = ""
		m.inputPrompt = fmt.Sprintf("The split needs a network fee of %s XFG, more than the %s XFG you approved. "+
			"Nothing was sent. Type YES to split for that fee:",
			formatAtomicAmount(strconv.FormatUint(refused.Data.NeededFee, 10), xfgDecimals),
			formatAtomicAmount(strconv.FormatUint(m.swapSplit.SplitFee, 10), xfgDecimals))
		m.swapSplit.SplitFee = refused.Data.NeededFee
		m.currentView = viewCrossSwapSplitConfirm
		return m, nil
	}
	lines := []string{"Split sent. Transaction:", msg.txHash,
		"Start the swap again when it has confirmed. No swap was started."}
	if msg.err != nil {
		lines = []string{"Split failed.", msg.err.Error()}
		var unknown splitOutcomeUnknown
		if errors.As(msg.err, &unknown) {
			lines = []string{"The split may have been sent.", "Check the wallet before trying again.", msg.err.Error()}
		}
	}
	// Do not pull the user out of something else they have since opened.
	if elsewhere {
		for _, line := range lines {
			m.appendLog(line)
		}
		return m, nil
	}
	return m.showSwapNotice(lines...), nil
}
