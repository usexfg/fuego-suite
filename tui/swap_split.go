package main

import (
	"context"
	"errors"
	"fmt"
	"strconv"

	tea "github.com/charmbracelet/bubbletea"
)

// The daemon's code for a sale whose wallet cannot fund both transactions.
const swapFundingNotReady = -32010

// Blocks until the split's outputs can be spent: the block that takes it and three more.
const splitConfirmationBlocks = 4

type swapFundingData struct {
	Status           string `json:"status"`
	XFGAmount        uint64 `json:"xfg_amount"`
	SpendableOutputs uint64 `json:"spendable_outputs"`
	SplitFee         uint64 `json:"split_fee"`
	WaitBlocks       uint64 `json:"wait_blocks"`
	BlockSeconds     uint64 `json:"block_seconds"`
}

func (d swapFundingData) minutes(blocks uint64) uint64 {
	return (blocks*d.BlockSeconds + 59) / 60
}

func (d swapFundingData) splitQuestion() string {
	opening := "Your XFG is not divided in a way that can fund this swap."
	if d.SpendableOutputs == 1 {
		opening = "Your XFG is in one piece."
	}
	return fmt.Sprintf("%s A swap needs two: one for the swap and one for the fee. Split it now? "+
		"This sends XFG to yourself, costs %s XFG and takes about %d minutes. Type YES to split:",
		opening, formatAtomicAmount(strconv.FormatUint(d.SplitFee, 10), xfgDecimals), d.minutes(splitConfirmationBlocks))
}

type swapSplitMsg struct {
	txHash string
	err    error
}

func (c *SwapDaemonClient) SplitSwapOutputs(ctx context.Context, xfgAmount, maxFee uint64) (string, error) {
	if err := c.verifyContext(ctx); err != nil {
		return "", err
	}
	var response struct {
		TxHash string `json:"tx_hash"`
	}
	params := map[string]any{
		"xfg_amount": strconv.FormatUint(xfgAmount, 10),
		"max_fee":    strconv.FormatUint(maxFee, 10),
		"approved":   true,
	}
	err := c.call(ctx, "split_swap_outputs", params, &response, true)
	return response.TxHash, err
}

func splitSwapOutputsCmd(client *SwapDaemonClient, funding swapFundingData) tea.Cmd {
	return func() tea.Msg {
		ctx, cancel := swapCommandContext()
		defer cancel()
		txHash, err := client.SplitSwapOutputs(ctx, funding.XFGAmount, funding.SplitFee)
		return swapSplitMsg{txHash: txHash, err: err}
	}
}

// Turns a refusal for undivided or unconfirmed outputs into the question or the wait.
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
		m.statusMsg = fmt.Sprintf("Your XFG is still confirming, about %d minutes left.", funding.minutes(funding.WaitBlocks))
		m.appendLog(m.statusMsg)
		m.currentView = viewMenu
	default:
		return m, false
	}
	return m, true
}

func (m model) handleSwapSplitAnswer(value string) (tea.Model, tea.Cmd) {
	m.inputBuf = ""
	m.currentView = viewMenu
	if value != "YES" {
		m.statusMsg = "Split cancelled, nothing sent"
		return m, nil
	}
	m.statusMsg = "Splitting your XFG"
	return m, splitSwapOutputsCmd(m.swapClient, m.swapSplit)
}

func (m model) handleSwapSplit(msg swapSplitMsg) (tea.Model, tea.Cmd) {
	if msg.err != nil {
		m.appendLog(msg.err.Error())
		m.statusMsg = "Split failed"
		return m, nil
	}
	m.appendLog("Split sent: " + msg.txHash)
	m.appendLog("Start the swap again when it has confirmed. No swap was started.")
	m.statusMsg = "Split sent: " + msg.txHash
	return m, nil
}
