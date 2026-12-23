package interop

import (
	"testing"
	"time"

	"github.com/livekit/livekit-server/pkg/rtc"
	"github.com/livekit/livekit-server/pkg/rtc/transport/transportfakes"
	"github.com/livekit/livekit-server/pkg/sfu/buffer"
	"github.com/livekit/livekit-server/pkg/telemetry/prometheus"
	"github.com/livekit/protocol/livekit"
	"github.com/pion/webrtc/v4"
	"github.com/stretchr/testify/require"
)

// Follow pkg/rtc/transport_test.go: the fake handler only bridges signaling
// and delivery callbacks. PCTransport owns the server ICE, DTLS and SCTP.
func TestMeiLiTransportWithLiveKit(t *testing.T) {
	require.NoError(t, prometheus.Init("test", livekit.NodeType_SERVER))
	testChannels(t, switchWithLiveKit)
}

func switchWithLiveKit(t *testing.T, tracks chan *webrtc.TrackRemote) {
	cfg := &rtc.WebRTCConfig{BufferFactory: buffer.NewFactoryOfBufferFactory(500, 200).CreateBufferFactory()}
	cfg.SettingEngine = loopbackICE(t)
	handler := &transportfakes.FakeHandler{}
	answers := make(chan string, 2)
	handler.OnAnswerCalls(func(sd webrtc.SessionDescription, _ uint32, _ map[string]string) error {
		answers <- sd.SDP
		return nil
	})
	messages := make(chan string, 2)
	handler.OnDataMessageUnlabeledCalls(func(b []byte) { messages <- string(b) })
	params := rtc.TransportParams{Config: cfg, Handler: handler}
	if tracks != nil {
		params.EnabledPublishCodecs = []*livekit.Codec{{Mime: webrtc.MimeTypeOpus}}
		handler.OnTrackCalls(func(track *webrtc.TrackRemote, _ *webrtc.RTPReceiver) { tracks <- track })
	}
	tr, err := rtc.NewPCTransport(params)
	require.NoError(t, err)
	defer tr.Close()

	answer := func(offer webrtc.SessionDescription, id uint32) string {
		tr.SetPreferTCP(id == 2)
		require.NoError(t, tr.HandleRemoteDescription(offer, id))
		return await(t, answers)
	}
	receive := func(protocol string) func([]byte) error {
		require.Equal(t, protocol, await(t, messages))
		// The selected-pair notification updates LiveKit's connection details
		// independently of the DataChannel read. Require both before replying.
		require.Eventually(t, func() bool {
			return tr.GetICEConnectionType().String() == protocol
		}, 2*time.Second, 10*time.Millisecond, "LiveKit did not select %s", protocol)
		return tr.SendDataMessageUnlabeled
	}
	runSwitch(t, tracks, answer, receive)
}
