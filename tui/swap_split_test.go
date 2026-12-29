package main

import (
	"encoding/json"
	"net/http"
	"net/http/httptest"
	"strings"
	"testing"

	tea "github.com/charmbracelet/bubbletea"
)

func splitTestDaemon(t *testing.T, sent *[]map[string]any) *SwapDaemonClient {
	server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		var request struct {
			Method string         `json:"method"`
			Params map[string]any `json:"params"`
		}
		_ = json.NewDecoder(r.Body).Decode(&request)
		switch request.Method {
		case "status":
			_, _ = w.Write([]byte(`{"id":1,"result":{"network":"mainnet","profile":"mainnet"}}`))
		case "split_swap_outputs":
			*sent = append(*sent, request.Params)
			_, _ = w.Write([]byte(`{"id":1,"result":{"tx_hash":"cafe","fee":36000}}`))
		default:
			t.Errorf("unexpected method %s", request.Method)
		}
	}))
	t.Cleanup(server.Close)
	client := NewSwapDaemonClient(18902, strings.Repeat("a", 64), "mainnet")
	client.rpcURL = server.URL
	return client
}

func refusal(t *testing.T, data string) swapMutationMsg {
	var response swapRPCResponse
	if err := json.Unmarshal([]byte(`{"error":{"code":-32010,"message":"m","data":`+data+`}}`), &response); err != nil {
		t.Fatal(err)
	}
	return swapMutationMsg{method: "initiate_swap", err: response.Error}
}

const needsSplit = `{"status":"needs_split","xfg_amount":5000000,"spendable_outputs":1,"split_fee":36000,"block_seconds":480}`

func TestASplitIsSentOnlyAfterYES(t *testing.T) {
	for _, answer := range []string{"", "yes", "Y", "no", "YES"} {
		var sent []map[string]any
		start := model{swapClient: splitTestDaemon(t, &sent)}
		asked, command := start.handleSwapMutation(refusal(t, needsSplit))
		question := asked.(model)
		want := "Your XFG is in one piece. A swap needs two: one for the swap and one for the fee. Split it now? " +
			"This sends XFG to yourself, costs 0.0036 XFG and takes about 32 minutes. Type YES to split:"
		if command != nil || question.currentView != viewCrossSwapSplitConfirm || question.inputPrompt != want {
			t.Fatalf("view %v command %v prompt %q", question.currentView, command != nil, question.inputPrompt)
		}
		question.inputBuf = answer
		answered, command := question.handleCrossSwapInput("enter")
		if answer != "YES" {
			if command != nil || len(sent) != 0 {
				t.Fatalf("answer %q sent a split", answer)
			}
			continue
		}
		done, next := answered.(model).handleSwapSplit(command().(swapSplitMsg))
		if len(sent) != 1 || sent[0]["approved"] != true || sent[0]["xfg_amount"] != "5000000" || sent[0]["max_fee"] != "36000" {
			t.Fatalf("sent %v", sent)
		}
		// Nothing is started after a split.
		if next != nil {
			t.Fatal("a command followed the split")
		}
		for _, shown := range []string{"cafe", "Start the swap again when it has confirmed"} {
			if !strings.Contains(done.(model).View(), shown) {
				t.Fatalf("%q is not on the screen: %s", shown, done.(model).View())
			}
		}
	}
}

func TestOtherRefusalsAskNothing(t *testing.T) {
	several := strings.Replace(needsSplit, `"spendable_outputs":1`, `"spendable_outputs":3`, 1)
	asked, _ := model{}.handleSwapMutation(refusal(t, several))
	if prompt := asked.(model).inputPrompt; !strings.HasPrefix(prompt, "Your XFG is not divided in a way that can fund this swap.") {
		t.Fatalf("prompt %q", prompt)
	}
	for data, shown := range map[string]string{
		`{"status":"locked","wait_blocks":3,"block_seconds":480}`: "Your XFG is still confirming, about 24 minutes left.",
		`{"status":"locked","wait_blocks":4,"block_seconds":15}`:  "about 1 minute left.",
		`{"status":"insufficient"}`:                               "No swap was started.",
	} {
		next, command := model{}.handleSwapMutation(refusal(t, data))
		got := next.(model)
		if command != nil || got.currentView != viewCrossSwapNotice || !strings.Contains(got.View(), shown) {
			t.Fatalf("%s: view %v screen %s", data, got.currentView, got.View())
		}
		back, _ := got.handleKey(tea.KeyMsg{Type: tea.KeyEnter})
		if back.(model).currentView != viewMenu {
			t.Fatalf("Enter did not return from the notice")
		}
	}
}

func TestASplitNamesTheSavedSale(t *testing.T) {
	for _, id := range []string{"", "5555"} {
		var sent []map[string]any
		start := model{swapClient: splitTestDaemon(t, &sent)}
		data := needsSplit
		if id != "" {
			data = strings.Replace(needsSplit, `{`, `{"swap_id":"`+id+`",`, 1)
		}
		asked, _ := start.handleSwapMutation(refusal(t, data))
		question := asked.(model)
		question.inputBuf = "YES"
		_, command := question.handleCrossSwapInput("enter")
		command()
		got, named := sent[0]["swap_id"]
		if named != (id != "") || (named && got != id) {
			t.Fatalf("sale %q, sent %v", id, sent[0])
		}
	}
}

func TestASplitWithoutAnAnswerIsNotReportedAsFailed(t *testing.T) {
	for reply, unknown := range map[string]bool{
		`{"id":1,"error":{"code":-32000,"message":"the split fee is above max_fee"}}`: false,
		`{"id":1,"error":{"code":-32011,"message":"the wallet did not answer"}}`:      true,
		``: true,
	} {
		server := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
			var request struct {
				Method string `json:"method"`
			}
			_ = json.NewDecoder(r.Body).Decode(&request)
			if request.Method == "status" {
				_, _ = w.Write([]byte(`{"id":1,"result":{"network":"mainnet","profile":"mainnet"}}`))
				return
			}
			_, _ = w.Write([]byte(reply))
		}))
		client := NewSwapDaemonClient(18902, strings.Repeat("a", 64), "mainnet")
		client.rpcURL = server.URL
		message := splitSwapOutputsCmd(client, swapFundingData{XFGAmount: 1, SplitFee: 1})().(swapSplitMsg)
		server.Close()
		shown, _ := model{}.handleSwapSplit(message)
		screen := shown.(model).View()
		if strings.Contains(screen, "may have been sent") != unknown || strings.Contains(screen, "Split failed") == unknown {
			t.Fatalf("reply %q: %s", reply, screen)
		}
	}
}

func TestAHigherSplitFeeIsAskedAboutAgain(t *testing.T) {
	var sent []map[string]any
	start := model{swapClient: splitTestDaemon(t, &sent), currentView: viewCrossSwapNotice,
		swapSplit: swapFundingData{XFGAmount: 5000000, SplitFee: 36000}}
	var response swapRPCResponse
	body := `{"error":{"code":-32000,"message":"above max_fee","data":{"needed_fee":72000}}}`
	if err := json.Unmarshal([]byte(body), &response); err != nil {
		t.Fatal(err)
	}
	asked, command := start.handleSwapSplit(swapSplitMsg{err: response.Error})
	question := asked.(model)
	want := "The split needs a network fee of 0.0072 XFG, more than the 0.0036 XFG you approved. " +
		"Nothing was sent. Type YES to split for that fee:"
	if command != nil || len(sent) != 0 || question.currentView != viewCrossSwapSplitConfirm || question.inputPrompt != want {
		t.Fatalf("view %v command %v prompt %q", question.currentView, command != nil, question.inputPrompt)
	}
	question.inputBuf = "YES"
	_, command = question.handleCrossSwapInput("enter")
	command()
	if len(sent) != 1 || sent[0]["max_fee"] != "72000" {
		t.Fatalf("sent %v", sent)
	}
}
