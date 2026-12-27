package main

import (
	"strings"
	"testing"
)

func TestSwapDetailShowsPriceAndLock(t *testing.T) {
	view := model{crossSwapDetail: map[string]any{"ctrQuoted": "100000001", "ctrAmount": "101000002"}}.viewCrossSwapDetail()
	for _, line := range []string{
		"Agreed price (counterparty atomic): 100000001",
		"To lock, 1% fee included: 101000002",
	} {
		if !strings.Contains(view, line) {
			t.Fatalf("swap record lacks %q:\n%s", line, view)
		}
	}
}
