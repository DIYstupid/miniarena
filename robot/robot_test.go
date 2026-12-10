package main

import (
	"bytes"
	"context"
	"google.golang.org/protobuf/proto"
	"io"
	pb "miniarena-robot/gen"
	"net"
	"testing"
	"time"
)

type shortWriter struct{ bytes.Buffer }

func (w *shortWriter) Write(p []byte) (int, error) {
	if len(p) > 3 {
		p = p[:3]
	}
	return w.Buffer.Write(p)
}
func TestFrameRoundtripAndPartialWrites(t *testing.T) {
	w := &shortWriter{}
	data := EncodeFrame(4002, ^uint64(0), []byte{8, 1})
	if err := WriteFrame(w, data); err != nil {
		t.Fatal(err)
	}
	f, err := ReadFrame(&w.Buffer)
	if err != nil || f.Sequence != ^uint64(0) || f.ID != 4002 {
		t.Fatalf("%+v %v", f, err)
	}
	if _, err = ReadFrame(bytes.NewReader([]byte{0, 0, 0, 0})); err == nil {
		t.Fatal("truncated frame accepted")
	}
	data[0] = 255
	if _, err = ReadFrame(bytes.NewReader(data)); err == nil {
		t.Fatal("oversize frame accepted")
	}
}
func TestHistogramNearestRankUnorderedAndOverflow(t *testing.T) {
	h := Histogram{}
	if h.Percentile(.99) != nil {
		t.Fatal("empty percentile")
	}
	for _, ms := range []int{100, 1, 3, 2} {
		h.Record(time.Duration(ms) * time.Millisecond)
	}
	if h.Percentile(.5) != 2 || h.Percentile(.99) != 100 {
		t.Fatal(h.Report())
	}
	h.Record(20 * time.Second)
	if h.Percentile(.99) != ">10000" {
		t.Fatal(h.Report())
	}
}
func TestStateWatermarkAndRoomIsolation(t *testing.T) {
	stats := NewStats(0)
	b := Bot{player: 1, room: 9, stats: stats, pending: map[uint64]time.Time{2: time.Now().Add(-time.Millisecond), 4: time.Now()}}
	e := []*pb.PlayerState{{EntityId: 1, Alive: true, InputSequence: 2}}
	if err := b.state(9, 1, e, false); err != nil {
		t.Fatal(err)
	}
	if len(b.pending) != 1 || stats.Counters["commands_observed"] != 1 {
		t.Fatal("watermark")
	}
	if err := b.state(8, 2, e, false); err == nil {
		t.Fatal("cross room accepted")
	}
	if err := b.state(9, 1, e, false); err == nil {
		t.Fatal("old tick accepted")
	}
}
func TestBotIdleHoldsConnectionAndTerminatesReader(t *testing.T) {
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	defer listener.Close()
	done := make(chan error, 1)
	go func() {
		conn, err := listener.Accept()
		if err != nil {
			done <- err
			return
		}
		defer conn.Close()
		f, err := ReadFrame(conn)
		if err != nil || f.ID != 1001 {
			done <- io.ErrUnexpectedEOF
			return
		}
		data, _ := proto.Marshal(&pb.LoginResponse{SessionId: 99, PlayerId: 3})
		WriteFrame(conn, EncodeFrame(1002, 0, data))
		_, err = ReadFrame(conn)
		if err == io.EOF {
			err = nil
		}
		done <- err
	}()
	stats := NewStats(0)
	b := Bot{c: Config{Addr: listener.Addr().String(), Scenario: "idle", Prefix: "test", CommandRate: 20}, stats: stats, pending: map[uint64]time.Time{}}
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	start := time.Now()
	if err := b.Run(ctx, start.Add(200*time.Millisecond)); err != nil {
		t.Fatal(err)
	}
	if time.Since(start) < 190*time.Millisecond {
		t.Fatal("idle bot returned immediately")
	}
	if err := <-done; err != nil {
		t.Fatal(err)
	}
	if stats.Counters["connections_ok"] != 1 || stats.Counters["live_connections"] != 0 {
		t.Fatal(stats.Counters)
	}
}
func TestFailedDialIsNotConnected(t *testing.T) {
	l, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	addr := l.Addr().String()
	l.Close()
	s := NewStats(0)
	b := Bot{c: Config{Addr: addr}, stats: s}
	if err := b.connect(context.Background()); err == nil {
		b.stopRead()
		t.Fatal("dial unexpectedly succeeded")
	}
	if s.Counters["connections_ok"] != 0 || s.Counters["connect_attempts"] != 1 {
		t.Fatal(s.Counters)
	}
}
