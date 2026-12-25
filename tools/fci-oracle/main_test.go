package main

import (
	"encoding/json"
	"io"
	"math"
	"net/http"
	"strings"
	"testing"
)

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
		"APU0000703112":   "6.761",
		"APU0000703613":   "13.934",
	}
}

func buildReport(t *testing.T, bls fakeBLS) map[string]any {
	t.Helper()
	raw, err := build(&http.Client{Transport: bls}, "")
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
		"power":        0.194,
		"gas":          4.107,
		"milk":         4.187,
		"bread":        4.1337,
		"rice":         2.4582,
		"beef_ground":  14.9055,
		"beef_sirloin": 30.7192,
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

func TestBuildOmitsBothBeefKeysWhenOneSeriesIsMissing(t *testing.T) {
	for _, missing := range []string{"APU0000703112", "APU0000703613"} {
		bls := november2026()
		delete(bls, missing)
		report := buildReport(t, bls)
		for _, key := range []string{"beef_ground", "beef_sirloin"} {
			if _, ok := report[key]; ok {
				t.Errorf("missing %s: %s still written", missing, key)
			}
		}
		if notes, _ := report["_notes"].(map[string]any); notes["beef"] == nil {
			t.Errorf("missing %s: no beef note in %v", missing, report["_notes"])
		}
		if _, ok := report["gas"]; !ok {
			t.Errorf("missing %s: gas dropped", missing)
		}
	}
}

func TestBuildPairsBeefOnTheLatestSharedMonth(t *testing.T) {
	bls := november2026()
	bls["APU0000703112"] = "M11=6.761;M10=6.000;M09=5.000"
	bls["APU0000703613"] = "M10=13.000;M09=12.000"
	report := buildReport(t, bls)
	want := map[string]float64{"beef_ground": 13.2277, "beef_sirloin": 28.6601}
	for key, price := range want {
		got, ok := report[key].(float64)
		if !ok || math.Abs(got-price) > 0.00005 {
			t.Errorf("%s = %v, want %v", key, report[key], price)
		}
		provenance, _ := report["_provenance"].(map[string]any)
		if provenance[key+"_bls_period"] != "2026-10" {
			t.Errorf("%s period = %v", key, provenance[key+"_bls_period"])
		}
	}
}

func TestBuildLeavesBeefOutWithoutASharedMonth(t *testing.T) {
	bls := november2026()
	bls["APU0000703613"] = "M10=13.000"
	report := buildReport(t, bls)
	for _, key := range []string{"beef_ground", "beef_sirloin"} {
		if _, ok := report[key]; ok {
			t.Errorf("%s written from different months", key)
		}
	}
	if notes, _ := report["_notes"].(map[string]any); notes["beef"] == nil {
		t.Errorf("no beef note in %v", report["_notes"])
	}
}
