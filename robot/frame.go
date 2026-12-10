package main

import (
	"encoding/binary"
	"fmt"
	"io"
)

const FrameHeaderSize = 18
const MaxPayload = 64 * 1024

type Frame struct {
	ID       uint32
	Sequence uint64
	Payload  []byte
}

func EncodeFrame(id uint32, seq uint64, payload []byte) []byte {
	if len(payload) > MaxPayload {
		panic("payload too large")
	}
	out := make([]byte, FrameHeaderSize+len(payload))
	binary.BigEndian.PutUint32(out, uint32(len(out)))
	binary.BigEndian.PutUint32(out[4:], id)
	binary.BigEndian.PutUint64(out[10:], seq)
	copy(out[18:], payload)
	return out
}
func ReadFrame(r io.Reader) (Frame, error) {
	var header [FrameHeaderSize]byte
	if _, err := io.ReadFull(r, header[:]); err != nil {
		return Frame{}, err
	}
	n := binary.BigEndian.Uint32(header[:])
	if n < 18 || n > 18+MaxPayload {
		return Frame{}, fmt.Errorf("invalid frame size %d", n)
	}
	f := Frame{ID: binary.BigEndian.Uint32(header[4:]), Sequence: binary.BigEndian.Uint64(header[10:]), Payload: make([]byte, int(n)-18)}
	_, err := io.ReadFull(r, f.Payload)
	return f, err
}
func WriteFrame(w io.Writer, data []byte) error {
	for len(data) > 0 {
		n, err := w.Write(data)
		if err != nil {
			return err
		}
		if n == 0 {
			return io.ErrShortWrite
		}
		data = data[n:]
	}
	return nil
}
