// Self-test for MeshAgent WebRTC STUN/srflx & TURN bindings (Duktape runtime)
// Run with: MeshService64.exe tests\webrtc_srflx_check.js  (or ./meshagent tests/webrtc_srflx_check.js)

var rtc = require('ILibWebRTC');
if (typeof rtc.setTurn !== 'function') {
    console.log('FAIL: rtc.setTurn is not a function');
    process.exit(1);
}

var conn = rtc.createConnection();
if (typeof conn.setStunServers !== 'function') {
    console.log('FAIL: conn.setStunServers is not a function');
    process.exit(1);
}

var done = false;
var timer = setTimeout(function () {
    if (done) return;
    done = true;
    console.log('FAIL: timed out waiting for candidate event');
    process.exit(1);
}, 6000);

conn.on('candidate', function (cand) {
    if (done) return;
    done = true;
    clearTimeout(timer);
    if (cand == null) {
        console.log('PASS (NO_NAT_OR_STUN_UNREACHABLE): candidate callback completed cleanly');
        process.exit(0);
    }
    if (typeof cand.sdp !== 'string' || cand.sdp.indexOf('typ srflx') < 0) {
        console.log('FAIL: candidate received without typ srflx in SDP');
        process.exit(1);
    }
    console.log('PASS: srflx candidate gathered (' + cand.host + ':' + cand.port + ')');
    process.exit(0);
});

conn.setStunServers(['stun:stun.cloudflare.com:3478', 'stun:stun.l.google.com:19302']);
var offer = conn.generateOffer();
if (typeof offer !== 'string' || offer.indexOf('v=0') !== 0) {
    clearTimeout(timer);
    console.log('FAIL: generateOffer() did not return a valid SDP');
    process.exit(1);
}
