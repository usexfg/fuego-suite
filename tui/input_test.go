package main

import (
	"testing"

	tea "github.com/charmbracelet/bubbletea"
)

func pasteKey(text string) tea.KeyMsg {
	return tea.KeyMsg{Type: tea.KeyRunes, Runes: []rune(text), Paste: true}
}

func TestPasteFillsActiveInputField(t *testing.T) {
	m := model{currentView: viewSendTxAddr}
	next, _ := m.handleKey(pasteKey("fuego1qtestaddress"))
	if got := next.(model); got.inputBuf != "fuego1qtestaddress" {
		t.Fatalf("inputBuf = %q, want the pasted text", got.inputBuf)
	}
}

func TestPasteIsIgnoredOutsideInputFields(t *testing.T) {
	m := model{currentView: viewMenu}
	next, _ := m.handleKey(pasteKey("fuego1qtestaddress"))
	if got := next.(model); got.inputBuf != "" {
		t.Fatalf("inputBuf = %q, want empty on the menu", got.inputBuf)
	}
}

func TestBackspaceRemovesOneRune(t *testing.T) {
	m := model{currentView: viewSendTxAddr, inputBuf: "abcⲶ"}
	next, _ := m.editField("backspace", nil)
	if got := next.(model); got.inputBuf != "abc" {
		t.Fatalf("inputBuf = %q, want abc", got.inputBuf)
	}
}

func TestSendAmountNeedsConfirmation(t *testing.T) {
	m := model{
		currentView:   viewSendTxAmt,
		inputBuf:      "1.5",
		txAddr:        "fuego1qdest",
		runningW:      true,
		walletReady:   true,
		walletAddress: "fuego1qsource",
	}

	next, cmd := m.handleSubViewKey("enter")
	if cmd != nil {
		t.Fatal("entering the amount signed a transaction before confirmation")
	}
	got := next.(model)
	if got.currentView != viewSendTxConfirm {
		t.Fatalf("currentView = %v, want viewSendTxConfirm", got.currentView)
	}

	next, cmd = got.handleSubViewKey("enter")
	if cmd != nil {
		t.Fatal("confirmation without YES signed a transaction")
	}
	got = next.(model)
	if got.currentView != viewMenu {
		t.Fatalf("currentView = %v, want viewMenu after cancel", got.currentView)
	}

	got.currentView = viewSendTxConfirm
	got.inputBuf = "YES"
	next, cmd = got.handleSubViewKey("enter")
	if cmd == nil {
		t.Fatal("YES did not sign a transaction")
	}
	if got := next.(model); got.currentView != viewMenu {
		t.Fatalf("currentView = %v, want viewMenu after send", got.currentView)
	}
}
