package main

import (
	"flag"
	"fmt"
	"os"
	"time"
)

type Config struct {
	Addr, Scenario, Prefix, Output          string
	Bots, ConnectRate, CommandRate          int
	Duration, Warmup, Drain, ReconnectAfter time.Duration
}

func (c Config) Validate() error {
	if c.Bots < 1 || c.Bots > 100000 || c.ConnectRate < 1 || c.ConnectRate > 100000 || c.CommandRate < 1 || c.CommandRate > 60 || c.Duration <= 0 || c.Warmup < 0 || c.Warmup >= c.Duration || c.Drain <= 0 {
		return fmt.Errorf("invalid workload bounds")
	}
	switch c.Scenario {
	case "idle":
	case "pvp", "reconnect":
		if c.Bots%4 != 0 {
			return fmt.Errorf("PvP needs a multiple of four bots")
		}
	case "pve":
		if c.Bots%2 != 0 {
			return fmt.Errorf("PvE needs an even bot count")
		}
	case "mixed":
		if c.Bots%8 != 0 {
			return fmt.Errorf("mixed requires a multiple of eight bots")
		}
	default:
		return fmt.Errorf("scenario must be idle/pvp/pve/mixed/reconnect")
	}
	if len(c.Prefix) > 32 || c.Prefix == "" {
		return fmt.Errorf("prefix must contain 1-32 bytes")
	}
	return nil
}
func main() {
	c := Config{}
	flag.StringVar(&c.Addr, "addr", "127.0.0.1:9000", "TCP server")
	flag.StringVar(&c.Scenario, "scenario", "pve", "idle/pvp/pve/mixed/reconnect")
	flag.StringVar(&c.Prefix, "prefix", fmt.Sprintf("load_%d", time.Now().UnixNano()), "unique account prefix")
	flag.StringVar(&c.Output, "output", "robot.json", "JSON report")
	flag.IntVar(&c.Bots, "bots", 32, "concurrent clients")
	flag.IntVar(&c.ConnectRate, "rate", 32, "offered dial starts per second")
	flag.IntVar(&c.CommandRate, "commands", 20, "battle command slots per second per bot")
	flag.DurationVar(&c.Duration, "duration", 30*time.Second, "load duration including ramp")
	flag.DurationVar(&c.Warmup, "warmup", 5*time.Second, "exclude initial interval from combat latency histograms")
	flag.DurationVar(&c.Drain, "drain", 15*time.Second, "finish current battles after load ends")
	flag.DurationVar(&c.ReconnectAfter, "reconnect-after", 5*time.Second, "one forced reconnect per bot after this load time")
	flag.Parse()
	if err := c.Validate(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(2)
	}
	stats, err := Run(c)
	if err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(1)
	}
	fmt.Printf("wrote %s: %v\n", c.Output, stats.Counters)
	if stats.Counters["errors"] > 0 || stats.Counters["invariant_failures"] > 0 || stats.Counters["drain_timeouts"] > 0 {
		os.Exit(1)
	}
}
