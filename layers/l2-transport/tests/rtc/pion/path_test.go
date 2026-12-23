package interop

import (
	"testing"

	"github.com/pion/webrtc/v4"
	"github.com/stretchr/testify/require"
)

func TestSwitchFromUDPToTCP(t *testing.T) {
	testChannels(t, switchWithPion)
}

func switchWithPion(t *testing.T, tracks chan *webrtc.TrackRemote) {
	pc, err := webrtc.NewAPI(webrtc.WithSettingEngine(loopbackICE(t))).NewPeerConnection(webrtc.Configuration{})
	require.NoError(t, err)
	defer pc.Close()
	if tracks != nil {
		pc.OnTrack(func(track *webrtc.TrackRemote, _ *webrtc.RTPReceiver) { tracks <- track })
	}
	messages := make(chan webrtc.DataChannelMessage, 2)
	channels := make(chan *webrtc.DataChannel, 2)
	pc.OnDataChannel(func(dc *webrtc.DataChannel) {
		dc.OnMessage(func(msg webrtc.DataChannelMessage) { messages <- msg })
		channels <- dc
	})

	answer := func(offer webrtc.SessionDescription, _ uint32) string {
		require.NoError(t, pc.SetRemoteDescription(offer))
		sd, err := pc.CreateAnswer(nil)
		require.NoError(t, err)
		ready := webrtc.GatheringCompletePromise(pc)
		require.NoError(t, pc.SetLocalDescription(sd))
		await(t, ready)
		return pc.LocalDescription().SDP
	}
	var dc *webrtc.DataChannel
	receive := func(protocol string) func([]byte) error {
		if dc == nil {
			dc = await(t, channels)
		}
		msg := await(t, messages)
		require.True(t, msg.IsString)
		require.Equal(t, protocol, string(msg.Data))
		pair, err := pc.SCTP().Transport().ICETransport().GetSelectedCandidatePair()
		require.NoError(t, err)
		require.NotNil(t, pair)
		require.Equal(t, protocol, pair.Local.Protocol.String())
		return dc.Send
	}
	runSwitch(t, tracks, answer, receive)
}
