package main

import (
	"encoding/json"
	"errors"
	"io"
	"math"
	"net/http"
	"os"
	"path/filepath"
	"runtime"
	"strings"
	"testing"
	"time"
)

var christmas2026 = time.Date(2026, time.December, 25, 12, 0, 0, 0, time.UTC)

type fakeBLS map[string]string

func (f fakeBLS) RoundTrip(*http.Request) (*http.Response, error) {
	var series []string
	for id, values := range f {
		var data []string
		for _, value := range strings.Split(values, ";") {
			period, price, dated := strings.Cut(value, "=")
			if !dated {
				period, price = "M11", value
			}
			data = append(data, `{"year":"2026","period":"`+period+`","value":"`+price+`"}`)
		}
		series = append(series, `{"seriesID":"`+id+`","data":[`+strings.Join(data, ",")+`]}`)
	}
	body := `{"status":"REQUEST_SUCCEEDED","Results":{"series":[` + strings.Join(series, ",") + `]}}`
	return &http.Response{StatusCode: 200, Body: io.NopCloser(strings.NewReader(body)), Header: http.Header{}}, nil
}

func november2026() fakeBLS {
	return fakeBLS{
		headlineCPISeries: "336.040",
		"APU000072610":    "0.194",
		"APU00007471A":    "4.107",
		"APU0000709112":   "4.187",
		"APU0000702111":   "1.875",
		"APU0000701312":   "1.115",
		"APU0000708111":   "2.301",
		"APU0000703613":   "13.934",
	}
}

func buildReport(t *testing.T, bls fakeBLS) map[string]any {
	t.Helper()
	return buildReportAt(t, bls, christmas2026)
}

func buildReportAt(t *testing.T, bls fakeBLS, now time.Time) map[string]any {
	t.Helper()
	raw, err := build(&http.Client{Transport: bls}, "", now)
	if err != nil {
		t.Fatal(err)
	}
	report := map[string]any{}
	if err := json.Unmarshal(raw, &report); err != nil {
		t.Fatalf("%v\n%s", err, raw)
	}
	return report
}

func TestBuildWritesEveryPriceKeyPerDaemonUnit(t *testing.T) {
	report := buildReport(t, november2026())
	want := map[string]float64{
		"power": 0.194,
		"gas":   4.107,
		"milk":  4.187,
		"bread": 4.1337,
		"rice":  2.4582,
		"eggs":  2.301,
		"beef":  30.7192,
	}
	for key, price := range want {
		got, ok := report[key].(float64)
		if !ok || math.Abs(got-price) > 0.00005 {
			t.Errorf("%s = %v, want %v", key, report[key], price)
		}
	}
	for key := range report {
		if _, ok := want[key]; !ok && !strings.HasPrefix(key, "_") {
			t.Errorf("unexpected price key %s", key)
		}
	}
}

type roundTrip func(*http.Request) (*http.Response, error)

func (f roundTrip) RoundTrip(r *http.Request) (*http.Response, error) { return f(r) }

func readPrices(t *testing.T, path string) map[string]any {
	t.Helper()
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	report := map[string]any{}
	if err := json.Unmarshal(raw, &report); err != nil {
		t.Fatalf("%v\n%s", err, raw)
	}
	return report
}

func TestOnceReplacesTheFileAndAFailureKeepsIt(t *testing.T) {
	out := filepath.Join(t.TempDir(), "sub", "fci_oracle.json")
	f := fetcher{client: &http.Client{Transport: november2026()}, out: out, log: io.Discard,
		now: func() time.Time { return christmas2026 }}
	if err := f.once(); err != nil {
		t.Fatal(err)
	}
	f.client = &http.Client{Transport: roundTrip(func(*http.Request) (*http.Response, error) {
		return nil, errors.New("network down")
	})}
	if err := f.once(); err == nil {
		t.Error("no error")
	}
	if readPrices(t, out)["gas"] != 4.107 {
		t.Errorf("old file lost")
	}
	entries, err := os.ReadDir(filepath.Dir(out))
	if err != nil || len(entries) != 1 {
		t.Errorf("folder holds %v, %v", entries, err)
	}
	info, err := os.Stat(out)
	if err != nil || (runtime.GOOS != "windows" && info.Mode().Perm() != 0o644) {
		t.Errorf("mode %v, %v", info.Mode(), err)
	}
}

func TestBuildUsesTheLatestMonthAcrossAGap(t *testing.T) {
	bls := november2026()
	bls["APU00007471A"] = "M11=4.107;M09=3.000"
	bls["APU0000709112"] = "M09=4.000"
	report := buildReport(t, bls)
	if report["gas"] != 4.107 || report["milk"] != 4.0 {
		t.Errorf("gas %v milk %v", report["gas"], report["milk"])
	}
}

func TestBuildLeavesOutPricesMoreThanFourMonthsOld(t *testing.T) {
	bls := november2026()
	bls["APU0000709112"] = "M07=4.000"
	bls["APU0000702111"] = "M08=1.800"
	report := buildReport(t, bls)
	if _, ok := report["milk"]; ok {
		t.Errorf("five month old milk written")
	}
	if _, ok := report["bread"]; !ok {
		t.Errorf("four month old bread dropped")
	}
	notes, _ := report["_notes"].(map[string]any)
	if notes["milk"] == nil {
		t.Errorf("no note: %v", notes)
	}
	if _, ok := report["_provenance"].(map[string]any)["milk_bls_value"]; ok {
		t.Errorf("provenance for an omitted price")
	}

	later := time.Date(2027, time.April, 1, 0, 0, 0, 0, time.UTC)
	if _, err := build(&http.Client{Transport: november2026()}, "", later); err == nil {
		t.Errorf("a report with no current price")
	}
}

func TestRequestNamesTheToolOnlyAndBoundsTheAnswer(t *testing.T) {
	var agent string
	transport := roundTrip(func(r *http.Request) (*http.Response, error) {
		agent = r.Header.Get("User-Agent")
		body := strings.Repeat(" ", maxResponseBytes+1)
		return &http.Response{StatusCode: 200, Body: io.NopCloser(strings.NewReader(body)), Header: http.Header{}}, nil
	})
	_, err := build(&http.Client{Transport: transport}, "", christmas2026)
	if err == nil || !strings.Contains(err.Error(), "4 MiB") {
		t.Errorf("error = %v", err)
	}
	if agent != "fuego-fci-oracle/1.0" {
		t.Errorf("User-Agent = %q", agent)
	}
}
