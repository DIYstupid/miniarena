package main

import (
	"context"
	"fmt"
	"google.golang.org/protobuf/proto"
	"math"
	pb "miniarena-robot/gen"
	"net"
	"sort"
	"time"
)

type incoming struct {
	frame Frame
	err   error
}
type Bot struct {
	id                                    int
	c                                     Config
	stats                                 *Stats
	conn                                  net.Conn
	events                                chan incoming
	stopRead                              func()
	seq, session, player, room            uint64
	phase                                 string
	mode                                  int32
	entities                              []*pb.PlayerState
	pending                               map[uint64]time.Time
	loginStart, lastState, reconnectStart time.Time
	didReconnect                          bool
	lastTick                              uint64
	settled                               map[string]bool
}

func (b *Bot) connect(ctx context.Context) error {
	start := time.Now()
	b.stats.Add("connect_attempts", 1)
	conn, err := (&net.Dialer{Timeout: 3 * time.Second}).DialContext(ctx, "tcp", b.c.Addr)
	if err != nil {
		return err
	}
	b.conn = conn
	b.stats.Add("connections_ok", 1)
	b.stats.Add("live_connections", 1)
	b.stats.Record("connect", time.Since(start))
	b.seq = 0
	ch := make(chan incoming, 32)
	stop := make(chan struct{})
	done := make(chan struct{})
	b.events = ch
	go func() {
		defer close(done)
		for {
			f, err := ReadFrame(conn)
			if err == nil {
				b.stats.Add("bytes_received", int64(FrameHeaderSize+len(f.Payload)))
			}
			select {
			case ch <- incoming{f, err}:
			case <-stop:
				return
			}
			if err != nil {
				return
			}
		}
	}()
	b.stopRead = func() {
		close(stop)
		conn.Close()
		<-done
		b.stats.Add("live_connections", -1)
		b.stats.Add("connections_closed", 1)
	}
	return nil
}
func (b *Bot) send(id uint32, m proto.Message, command bool) error {
	started := time.Now()
	data, err := proto.Marshal(m)
	if err != nil {
		return err
	}
	b.seq++
	b.conn.SetWriteDeadline(time.Now().Add(3 * time.Second))
	err = WriteFrame(b.conn, EncodeFrame(id, b.seq, data))
	if err != nil {
		return err
	}
	b.stats.Add("bytes_sent", int64(18+len(data)))
	b.stats.Add("frames_sent", 1)
	if command {
		b.stats.Add("commands_written", 1)
		if len(b.pending) >= 4096 {
			return fmt.Errorf("pending command bound reached")
		}
		b.pending[b.seq] = started
	}
	return nil
}
func (b *Bot) match() error {
	b.phase = "matching"
	b.stats.Add("match_requests", 1)
	return b.send(2001, &pb.MatchStartRequest{Mode: b.mode}, false)
}
func (b *Bot) Run(ctx context.Context, loadEnd time.Time) error {
	b.mode = 1
	if b.c.Scenario == "pve" || (b.c.Scenario == "mixed" && b.id%8 >= 4) {
		b.mode = 2
	}
	b.settled = map[string]bool{}
	if err := b.connect(ctx); err != nil {
		return err
	}
	defer func() {
		if b.stopRead != nil {
			b.stopRead()
		}
		b.stats.Add("commands_censored_shutdown", int64(len(b.pending)))
	}()
	b.loginStart = time.Now()
	b.phase = "login"
	if err := b.send(1001, &pb.LoginRequest{Username: fmt.Sprintf("%s_%d", b.c.Prefix, b.id), Password: "load-local-only"}, false); err != nil {
		return err
	}
	heartbeat := time.NewTicker(1500 * time.Millisecond)
	defer heartbeat.Stop()
	interval := time.Second / time.Duration(b.c.CommandRate)
	commands := time.NewTicker(interval)
	defer commands.Stop()
	lastSlot := time.Now()
	step := 0
	for {
		if !time.Now().Before(loadEnd) && (b.phase == "idle" || b.phase == "lobby") {
			return nil
		}
		select {
		case <-ctx.Done():
			if b.phase != "idle" && b.phase != "lobby" {
				b.stats.Add("drain_timeouts", 1)
			}
			return nil
		case <-heartbeat.C:
			if err := b.send(1101, &pb.HeartbeatRequest{ClientTimeMs: uint64(time.Now().UnixMilli())}, false); err != nil {
				return err
			}
		case t := <-commands.C:
			slots := max(int64(1), int64(t.Sub(lastSlot)/interval))
			lastSlot = t
			if b.phase == "battle" {
				b.stats.Add("battle_slots_offered", slots)
				b.stats.Add("scheduler_slots_missed", slots-1)
				if b.c.Scenario == "reconnect" && !b.didReconnect && time.Since(b.stats.Start) >= b.c.ReconnectAfter {
					b.didReconnect = true
					b.reconnectStart = time.Now()
					b.stats.Add("reconnect_attempts", 1)
					b.stats.Add("commands_censored_reconnect", int64(len(b.pending)))
					clear(b.pending)
					b.stopRead()
					b.stopRead = nil
					time.Sleep(50 * time.Millisecond)
					if err := b.connect(ctx); err != nil {
						return err
					}
					b.phase = "reconnecting"
					b.lastTick = 0
					if err := b.send(5001, &pb.ReconnectRequest{SessionId: b.session, PlayerId: b.player, RoomId: b.room}, false); err != nil {
						return err
					}
					continue
				}
				step++
				if err := b.command(step); err != nil {
					return err
				}
			}
			now := time.Now()
			for seq, sent := range b.pending {
				if now.Sub(sent) > 5*time.Second {
					delete(b.pending, seq)
					b.stats.Add("commands_expired", 1)
				}
			}
		case event := <-b.events:
			if event.err != nil {
				return event.err
			}
			if err := b.handle(event.frame, loadEnd); err != nil {
				return err
			}
		}
	}
}
func decode(f Frame, m proto.Message) error { return proto.Unmarshal(f.Payload, m) }
func (b *Bot) handle(f Frame, loadEnd time.Time) error {
	switch f.ID {
	case 1002:
		var m pb.LoginResponse
		if err := decode(f, &m); err != nil {
			return err
		}
		if m.ErrorCode != 0 {
			b.stats.Add("login_rejected", 1)
			return fmt.Errorf("login rejected %d", m.ErrorCode)
		}
		b.session = m.SessionId
		b.player = m.PlayerId
		b.stats.Add("login_ok", 1)
		b.stats.Record("login", time.Since(b.loginStart))
		b.phase = "idle"
		if b.c.Scenario != "idle" && time.Now().Before(loadEnd) {
			return b.match()
		}
	case 2002:
		var m pb.MatchStartResponse
		if err := decode(f, &m); err != nil {
			return err
		}
		if m.ErrorCode != 0 {
			b.stats.Add("match_rejected", 1)
			return fmt.Errorf("match rejected %d", m.ErrorCode)
		}
	case 2004:
		var m pb.MatchSuccessNotify
		if err := decode(f, &m); err != nil {
			return err
		}
		if m.Mode != b.mode {
			return b.invariant("wrong match mode")
		}
		b.room = m.RoomId
		b.phase = "room"
		b.stats.Add("matched_players", 1)
		return b.send(3001, &pb.EnterRoomRequest{RoomId: b.room, SessionId: b.session}, false)
	case 3002:
		var m pb.EnterRoomResponse
		if err := decode(f, &m); err != nil {
			return err
		}
		if m.ErrorCode != 0 {
			return fmt.Errorf("enter rejected %d", m.ErrorCode)
		}
		return b.send(3003, &pb.PlayerReadyRequest{}, false)
	case 3004:
		var m pb.BattleStartNotify
		if err := decode(f, &m); err != nil {
			return err
		}
		if m.RoomId != b.room {
			return b.invariant("battle room mismatch")
		}
		b.phase = "battle"
		b.lastTick = 0
		b.stats.Add("battle_starts", 1)
	case 4004:
		var m pb.BattleStateNotify
		if err := decode(f, &m); err != nil {
			return err
		}
		return b.state(m.RoomId, m.Tick, m.Players, false)
	case 5003:
		var m pb.BattleSnapshotNotify
		if err := decode(f, &m); err != nil {
			return err
		}
		b.stats.Add("reconnect_snapshots", 1)
		b.stats.Record("reconnect_snapshot", time.Since(b.reconnectStart))
		b.phase = "battle"
		return b.state(m.RoomId, m.CurrentTick, m.Players, true)
	case 5002:
		var m pb.ReconnectResponse
		if err := decode(f, &m); err != nil {
			return err
		}
		if m.ErrorCode != 0 {
			return fmt.Errorf("reconnect rejected %d", m.ErrorCode)
		}
		if m.State == "lobby" {
			b.phase = "lobby"
			if time.Now().Before(loadEnd) {
				return b.match()
			}
		} else if m.State == "settlement" {
			b.phase = "settlement"
		} else if m.State != "battle" {
			return b.invariant("unexpected reconnect state")
		}
	case 6001:
		b.phase = "settlement"
	case 6002:
		var m pb.BattleSettlementNotify
		if err := decode(f, &m); err != nil {
			return err
		}
		if m.PlayerId != b.player || m.MatchId == "" || b.settled[m.MatchId] {
			return b.invariant("wrong or duplicate settlement")
		}
		// Only retain the last ID; duplicates are ordered on a single TCP stream.
		clear(b.settled)
		b.settled[m.MatchId] = true
		b.stats.Add("settlements_received", 1)
		b.stats.Add("damage_dealt", int64(m.DamageDealt))
		if m.Won {
			b.stats.Add("wins_received", 1)
		}
		if !b.lastState.IsZero() {
			b.stats.Record("last_state_to_settlement", time.Since(b.lastState))
		}
		b.stats.Add("commands_censored_settlement", int64(len(b.pending)))
		clear(b.pending)
		b.phase = "lobby"
		b.entities = nil
		if time.Now().Before(loadEnd) {
			return b.match()
		}
	}
	return nil
}
func (b *Bot) invariant(message string) error {
	b.stats.Add("invariant_failures", 1)
	return fmt.Errorf("invariant: %s", message)
}
func (b *Bot) state(room, tick uint64, entities []*pb.PlayerState, snapshot bool) error {
	if room != b.room {
		return b.invariant("cross-room state")
	}
	if !snapshot && tick <= b.lastTick {
		return b.invariant("non-increasing tick")
	}
	b.lastTick = tick
	b.entities = entities
	b.lastState = time.Now()
	b.stats.Add("states_received", 1)
	for _, p := range entities {
		if p.EntityId == b.player {
			if !p.Alive {
				b.stats.Add("commands_censored_death", int64(len(b.pending)))
				clear(b.pending)
				return nil
			}
			for seq, sent := range b.pending {
				if seq <= p.InputSequence {
					b.stats.Record("command_to_watermark", time.Since(sent))
					b.stats.Add("commands_observed", 1)
					delete(b.pending, seq)
				}
			}
		}
	}
	return nil
}
func (b *Bot) command(step int) error {
	var me *pb.PlayerState
	for _, p := range b.entities {
		if p.EntityId == b.player {
			me = p
			break
		}
	}
	if me == nil || !me.Alive {
		b.stats.Add("slots_without_live_player", 1)
		return nil
	}
	targets := []*pb.PlayerState{}
	for _, p := range b.entities {
		if p.Alive && p.TeamId != me.TeamId && p.EntityId != b.player {
			targets = append(targets, p)
		}
	}
	sort.Slice(targets, func(i, j int) bool {
		a, z := targets[i], targets[j]
		da := math.Hypot(float64(a.PositionX-me.PositionX), float64(a.PositionY-me.PositionY))
		dz := math.Hypot(float64(z.PositionX-me.PositionX), float64(z.PositionY-me.PositionY))
		if da == dz {
			return a.EntityId < z.EntityId
		}
		return da < dz
	})
	dx, dy := -me.PositionX, -me.PositionY
	if len(targets) > 0 {
		target := targets[0]
		dx = target.PositionX - me.PositionX
		dy = target.PositionY - me.PositionY
		choice := (step + b.id) % 5
		if choice == 3 {
			b.stats.Add("commands_attempted", 1)
			return b.send(4002, &pb.PlayerAttackRequest{TargetId: target.EntityId}, true)
		}
		if choice == 4 {
			b.stats.Add("commands_attempted", 1)
			return b.send(4003, &pb.PlayerSkillRequest{SkillId: int32(step%3 + 1), TargetId: target.EntityId, TargetX: target.PositionX, TargetY: target.PositionY}, true)
		}
		if math.Hypot(float64(dx), float64(dy)) < 40 {
			dx = 0
			dy = 0
		}
	}
	b.stats.Add("commands_attempted", 1)
	return b.send(4001, &pb.PlayerMoveRequest{DirectionX: dx, DirectionY: dy}, true)
}
