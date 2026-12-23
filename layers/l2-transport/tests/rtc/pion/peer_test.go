package interop

import (
	"bufio"
	"context"
	"fmt"
	"net"
	"os"
	"os/exec"
	"strings"
	"testing"
	"time"

	"github.com/pion/webrtc/v4"
	"github.com/stretchr/testify/require"
)

// Mirror Pion examples/ice-tcp, restricted to a loopback listener.
func loopbackICE(t *testing.T) webrtc.SettingEngine {
	t.Helper()
	listener, err := net.ListenTCP("tcp4", &net.TCPAddr{IP: net.IPv4(127, 0, 0, 1)})
	require.NoError(t, err)
	mux := webrtc.NewICETCPMux(nil, listener, 8)
	t.Cleanup(func() { _ = mux.Close() })
	var settings webrtc.SettingEngine
	settings.SetNetworkTypes([]webrtc.NetworkType{webrtc.NetworkTypeUDP4, webrtc.NetworkTypeTCP4})
	settings.SetLite(true)
	settings.SetIncludeLoopbackCandidate(true)
	settings.SetIPFilter(func(ip net.IP) bool { return ip.IsLoopback() })
	settings.SetICETCPMux(mux)
	return settings
}

// Run the data-only case independently so a media track cannot mask a
// regression in application-only BUNDLE negotiation.
func testChannels(t *testing.T, run func(*testing.T, chan *webrtc.TrackRemote)) {
	t.Helper()
	t.Run("data", func(t *testing.T) { run(t, nil) })
	t.Run("data_and_opus", func(t *testing.T) { run(t, make(chan *webrtc.TrackRemote, 2)) })
}

func checkOpus(t *testing.T, track *webrtc.TrackRemote, first, end int) {
	t.Helper()
	require.Equal(t, webrtc.MimeTypeOpus, strings.ToLower(track.Codec().MimeType))
	require.Equal(t, uint32(48000), track.Codec().ClockRate)
	require.NoError(t, track.SetReadDeadline(time.Now().Add(4*time.Second)))
	for i := first; i < end; i++ {
		packet, _, err := track.ReadRTP()
		require.NoError(t, err)
		require.Equal(t, uint32(101), packet.SSRC)
		require.Equal(t, uint8(111), packet.PayloadType)
		require.Equal(t, uint16(100+i), packet.SequenceNumber)
		require.Equal(t, uint32(960*i), packet.Timestamp)
		require.Equal(t, []byte{0xf8, 0xff, 0xfe}, packet.Payload)
	}
}

// Both answerers use the same real C++ peer. Filter candidates so the second
// exchange must traverse TCP on the original DataChannel.
func runSwitch(t *testing.T, tracks <-chan *webrtc.TrackRemote,
	answer func(webrtc.SessionDescription, uint32) string, receive func(string) func([]byte) error) {
	t.Helper()
	ctx, cancel := context.WithTimeout(t.Context(), 20*time.Second)
	defer cancel()
	var track *webrtc.TrackRemote
	var args []string
	if tracks != nil {
		args = append(args, "--opus")
	}
	peer := exec.CommandContext(ctx, os.Getenv("MEILI_RTC_CALLER"), args...)
	peer.Stderr = os.Stderr
	in, err := peer.StdinPipe()
	require.NoError(t, err)
	out, err := peer.StdoutPipe()
	require.NoError(t, err)
	require.NoError(t, peer.Start())
	defer func() {
		if peer.ProcessState == nil {
			cancel()
			_ = peer.Wait()
		}
	}()
	r := bufio.NewReader(out)
	for i, protocol := range []string{"udp", "tcp"} {
		t.Logf("checking %s", protocol)
		offer, err := r.ReadString(0)
		require.NoError(t, err)
		sd := webrtc.SessionDescription{Type: webrtc.SDPTypeOffer, SDP: strings.TrimSuffix(offer, "\x00")}
		sdp := selectTransport(answer(sd, uint32(i+1)), protocol)
		require.True(t, strings.Contains(sdp, "a=candidate:"), "missing %s candidate", protocol)
		_, err = fmt.Fprint(in, sdp, "\x00")
		require.NoError(t, err)
		send := receive(protocol)
		require.NoError(t, send([]byte(protocol)))
		if tracks != nil {
			if i == 0 {
				track = await(t, tracks)
				checkOpus(t, track, 0, 1)
			} else {
				// This is the original TrackRemote, including after restart.
				checkOpus(t, track, 1, 4)
			}
			require.NoError(t, send([]byte("opus")))
		}
	}
	require.NoError(t, peer.Wait())
}

func await[T any](t *testing.T, ch <-chan T) T {
	t.Helper()
	select {
	case value := <-ch: // GatheringCompletePromise signals by closing.
		return value
	case <-time.After(5 * time.Second):
		t.Fatal("timed out waiting for the RTC peer")
		var zero T
		return zero
	}
}

func selectTransport(sdp, protocol string) string {
	var lines []string
	for _, line := range strings.Split(sdp, "\r\n") {
		if strings.HasPrefix(line, "a=candidate:") {
			fields := strings.Fields(line)
			if len(fields) < 3 || !strings.EqualFold(fields[2], protocol) {
				continue
			}
		}
		lines = append(lines, line)
	}
	return strings.Join(lines, "\r\n")
}
