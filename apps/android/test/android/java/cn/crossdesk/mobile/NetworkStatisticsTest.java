package cn.crossdesk.mobile;

import org.json.JSONObject;
import org.junit.Test;
import static org.junit.Assert.*;

public class NetworkStatisticsTest {
    static JSONObject report(int mode,boolean srtp,double rtt)throws Exception{
        return new JSONObject().put("mode",mode).put("srtp",srtp).put("rtt",rtt).put("video",traffic(8000000,0,.02)).put("audio",traffic(64000,0,.01)).put("data",traffic(2000,3000,.03)).put("total",traffic(8066000,3000,.06));
    }
    private static JSONObject traffic(long in,long out,double loss)throws Exception{return new JSONObject().put("inbound",in).put("outbound",out).put("loss",loss);}

    @Test public void staleReportsAndRttExpireIndependently()throws Exception{
        RemoteNetworkStatistics state=new RemoteNetworkStatistics();state.receive(new RemoteNetworkStatistics.Report(report(0,true,20)),10);state.receive(new RemoteNetworkStatistics.Report(report(0,true,100)),11);assertEquals(40,state.snapshot(11).rtt,.0001);
        for(double invalid:new double[]{-1,2001})state.receive(new RemoteNetworkStatistics.Report(report(0,true,invalid)),12);
        assertEquals(40,state.snapshot(13.99).rtt,.0001);assertTrue(Double.isNaN(state.snapshot(14).rtt));assertNotNull(state.snapshot(14).report);assertNull(state.snapshot(15).report);
        state.receive(new RemoteNetworkStatistics.Report(report(0,true,0)),16);assertEquals(0,state.snapshot(16).rtt,0);
    }
    @Test public void submittedFramesAreCountedOnceAndIdleVideoExpires(){
        RemoteNetworkStatistics state=new RemoteNetworkStatistics();state.frame(1,100,1920,1080,10);state.frame(1,100,1920,1080,10.1);state.frame(2,200,1920,1080,10.2);
        assertEquals(2,state.snapshot(10.3).fps);assertEquals(150,state.snapshot(10.3).latency,.0001);assertEquals("1920 × 1080",state.snapshot(10.3).resolution());assertEquals(1,state.snapshot(11).fps);assertEquals(0,state.snapshot(11.3).fps);assertTrue(Double.isNaN(state.snapshot(11.3).latency));
    }

    @Test public void relayModeShowsAutoOptimizingOnlyWhenNotForceRelay()throws Exception{
        RemoteNetworkStatistics.Report relay=new RemoteNetworkStatistics.Report(report(1,true,40).put("connectionModeKey","relay_udp"));
        assertTrue(relay.isAutoOptimizingRelay(false));
        assertFalse(relay.isAutoOptimizingRelay(true));
        assertEquals(L10n.tr("UDP 中继")+" · "+L10n.tr("自动优化直连中"),relay.modeDisplayLabel(false));
        assertEquals(L10n.tr("UDP 中继"),relay.modeDisplayLabel(true));

        RemoteNetworkStatistics.Report direct=new RemoteNetworkStatistics.Report(report(0,true,12).put("connectionModeKey","public_direct"));
        assertFalse(direct.isAutoOptimizingRelay(false));
        assertEquals(L10n.tr("公网直连"),direct.modeDisplayLabel(false));
    }

    @Test public void networkChangeTrackerFiltersRssiJitterAndDetectsCapabilityTransitions(){
        assertEquals(1000L,CrossDeskApplication.NETWORK_CHANGE_DEBOUNCE_MS);
        RemoteNetworkStatistics.NetworkChangeTracker tracker=new RemoteNetworkStatistics.NetworkChangeTracker();
        int wifiVal=RemoteNetworkStatistics.networkCapabilityFingerprint(true,false,false,false,true);
        int wifiVpn=RemoteNetworkStatistics.networkCapabilityFingerprint(true,false,false,true,true);
        assertFalse(tracker.onAvailable("net1","wlan0|10.0.0.2",wifiVal));
        assertFalse(tracker.onCapabilitiesChanged("net1",null,wifiVal));
        assertTrue(tracker.onCapabilitiesChanged("net1",null,wifiVpn));
        assertTrue(tracker.onCapabilitiesChanged("net1",null,wifiVal));
    }

}
