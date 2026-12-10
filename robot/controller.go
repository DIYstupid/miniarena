package main

import (
	"context"
	"encoding/json"
	"fmt"
	"math"
	"os"
	"sync"
	"time"
)

type Histogram struct {
	Bins  [10002]uint64
	Count uint64
	MaxUS int64
}

func (h *Histogram) Record(d time.Duration) {
	us := max(int64(0), d.Microseconds())
	bucket := min(int64(10001), (us+999)/1000)
	h.Bins[bucket]++
	h.Count++
	h.MaxUS = max(h.MaxUS, us)
}
func (h *Histogram) Percentile(q float64) any {
	if h.Count == 0 {
		return nil
	}
	rank := uint64(math.Ceil(q * float64(h.Count)))
	var n uint64
	for i, c := range h.Bins {
		n += c
		if n >= rank {
			if i == 10001 {
				return ">10000"
			}
			return i
		}
	}
	return nil
}
func (h *Histogram) Report() map[string]any {
	bins := map[int]uint64{}
	for i, n := range h.Bins {
		if n > 0 {
			bins[i] = n
		}
	}
	return map[string]any{"count": h.Count, "p50_ms_upper": h.Percentile(.5), "p95_ms_upper": h.Percentile(.95), "p99_ms_upper": h.Percentile(.99), "max_ms": float64(h.MaxUS) / 1000, "bins_ms_upper": bins}
}

type Stats struct {
	mu                  sync.Mutex
	Counters            map[string]int64
	Histograms          map[string]*Histogram
	Errors              []string
	Start, MeasuredFrom time.Time
}

func NewStats(warmup time.Duration) *Stats {
	now := time.Now()
	return &Stats{Counters: map[string]int64{}, Histograms: map[string]*Histogram{}, Start: now, MeasuredFrom: now.Add(warmup)}
}
func (s *Stats) Add(k string, n int64) { s.mu.Lock(); s.Counters[k] += n; s.mu.Unlock() }
func (s *Stats) Record(k string, d time.Duration) {
	if k != "connect" && k != "login" && time.Now().Before(s.MeasuredFrom) {
		return
	}
	s.mu.Lock()
	defer s.mu.Unlock()
	h := s.Histograms[k]
	if h == nil {
		h = &Histogram{}
		s.Histograms[k] = h
	}
	h.Record(d)
}
func (s *Stats) Fail(err error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	s.Counters["errors"]++
	if len(s.Errors) < 20 {
		s.Errors = append(s.Errors, err.Error())
	}
}
func (s *Stats) Save(path string, c Config) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	hs := map[string]any{}
	for k, h := range s.Histograms {
		hs[k] = h.Report()
	}
	data, err := json.MarshalIndent(map[string]any{"schema": 1, "config": c, "elapsed_seconds": time.Since(s.Start).Seconds(), "counters": s.Counters, "latencies": hs, "error_samples": s.Errors, "latency_scope": "connect/login include ramp; other histograms exclude initial warmup; all counters include ramp and drain"}, "", "  ")
	if err != nil {
		return err
	}
	return os.WriteFile(path, append(data, '\n'), 0644)
}
func Run(c Config) (*Stats, error) {
	stats := NewStats(c.Warmup)
	loadEnd := stats.Start.Add(c.Duration)
	ctx, cancel := context.WithDeadline(context.Background(), loadEnd.Add(c.Drain))
	defer cancel()
	var wg sync.WaitGroup
	for i := 0; i < c.Bots; i++ {
		due := stats.Start.Add(time.Duration(float64(time.Second) * float64(i) / float64(c.ConnectRate)))
		if !due.Before(loadEnd) {
			stats.Add("not_launched", int64(c.Bots-i))
			break
		}
		if wait := time.Until(due); wait > 0 {
			time.Sleep(wait)
		}
		stats.Add("bots_launched", 1)
		wg.Add(1)
		go func(id int) {
			defer wg.Done()
			b := Bot{id: id, c: c, stats: stats, pending: map[uint64]time.Time{}}
			if err := b.Run(ctx, loadEnd); err != nil {
				if ctx.Err() == nil {
					stats.Fail(fmt.Errorf("bot %d: %w", id, err))
				} else {
					stats.Add("drain_timeouts", 1)
				}
			}
		}(i)
	}
	wg.Wait()
	err := stats.Save(c.Output, c)
	return stats, err
}
