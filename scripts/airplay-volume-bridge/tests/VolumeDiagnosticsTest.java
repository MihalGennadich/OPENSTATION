import ya.station.airplay.volume.VolumeDiagnostics;
import java.io.IOException;
public final class VolumeDiagnosticsTest {
 static void check(boolean ok){if(!ok)throw new AssertionError();}
 public static void main(String[] args)throws Exception{
  check(VolumeDiagnostics.reason(new IOException("volume observation expired")).equals("observation_expired"));
  check(VolumeDiagnostics.reason(new IOException("volume set deadline; outcome unknown")).equals("set_deadline_unknown"));
  check(VolumeDiagnostics.reason(new Exception(new IOException("volume set readback mismatch"))).equals("set_readback_mismatch"));
  check(VolumeDiagnostics.reason(new IOException("private payload\nsecret")).equals("unclassified"));
  VolumeDiagnostics.begin("get");Thread.sleep(25);
  check(VolumeDiagnostics.snapshot().contains("binder_busy=true"));
  VolumeDiagnostics.end();String s=VolumeDiagnostics.snapshot();
  check(s.contains("binder_op=get")&&s.contains("binder_busy=false")&&s.contains("binder_calls=1"));
  for(int i=0;i<100000;i++){VolumeDiagnostics.begin("get");VolumeDiagnostics.end();}
  long start=System.nanoTime();
  for(int i=0;i<1000000;i++){VolumeDiagnostics.begin("get");VolumeDiagnostics.end();}
  long ns=(System.nanoTime()-start)/1000000;
  System.out.println("PASS diagnostics: classified reasons, private messages excluded, blocked operation timing, counters; instrumentation_ns_per_pair="+ns);
 }
}
