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
		"APU0000708111":   "2.301",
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
