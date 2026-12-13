"""Run with JAVA_HOME and ANDROID_JAR for host-side session/ramp regression tests."""
import os, pathlib, subprocess, tempfile, unittest
ROOT=pathlib.Path(__file__).resolve().parents[1]/'music-assistant'
@unittest.skipUnless(os.environ.get('ANDROID_JAR') and os.environ.get('JAVA_HOME'),'Android SDK and JDK required')
class DuckingTests(unittest.TestCase):
 def test_session_isolation_and_ramps(self):
  source=r'''import java.util.*;
public class DuckingHarness {
 static void check(boolean v){if(!v)throw new AssertionError();}
 public static void main(String[] args){
  Set<Integer> receivers=new HashSet<>(Arrays.asList(42));
  String dump="Output thread 0x1\nT Name Active Client Session S\n0 yes 42 12 A\n1 yes 99 13 A\n2 yes 42 0 A\n3 no 42 14 A\n1 Effect Chains\nyes 42 66 A\nInput thread 0x2\nActive Client Session S\nyes 42 77 A\n";
  check(MaDucking.parseSessions(dump,receivers).equals(new HashSet<>(Arrays.asList(12))));
  check(MaDucking.parseSessions(dump,Collections.emptySet()).isEmpty());
  check(Math.abs(MaDucking.percentToDb(90)+20)<0.001);
  check(MaDucking.percentToDb(0)==0);
  check(Math.abs(MaDucking.percentToDb(99)+40)<0.001);
  check(Math.abs(MaDucking.percentToDb(Double.NaN)+20)<0.001);
  for(String state:Arrays.asList("connecting","listening","thinking","speaking"))
   check(MaDucking.shouldDuck(true,state,false));
  check(!MaDucking.shouldDuck(false,"listening",false));
  check(!MaDucking.shouldDuck(true,"idle",false));
  check(!MaDucking.shouldDuck(true,"error",false));
  check(MaDucking.shouldDuck(false,"idle",true));
  check(MaDucking.shouldDuck(false,"error",true));
  check(MaDucking.shouldDuck(true,"listening",true));
  check(MaLifecycle.due(true,false,0,0,0));
  check(!MaLifecycle.due(false,false,0,0,0));
  check(!MaLifecycle.due(true,true,0,0,0));
  check(!MaLifecycle.due(true,false,3,0,999999));
  check(!MaLifecycle.due(true,false,1,0,29999));
  check(MaLifecycle.due(true,false,1,0,30000));
  check(!MaLifecycle.due(true,false,2,0,119999));
  check(MaLifecycle.due(true,false,2,0,120000));
  float gain=0;
  for(int i=0;i<25;i++){float next=MaDucking.approach(gain,-18,10,250,700,-18);check(next<=gain&&next>=-18);gain=next;}
  check(Math.abs(gain+18)<0.001);
  for(int i=0;i<70;i++){float next=MaDucking.approach(gain,0,10,250,700,-18);check(next>=gain&&next<=0);gain=next;}
  check(Math.abs(gain)<0.001);
  check(MaDucking.approach(-9,0,10000,250,700,-18)==0);
  check(MaDucking.approach(-9,-18,10000,250,700,-18)==-18);
  check(MaDucking.approach(-9,-18,0,250,700,-18)==-9);
 }
}'''
  with tempfile.TemporaryDirectory() as tmp:
   harness=pathlib.Path(tmp)/'DuckingHarness.java';harness.write_text(source)
   jdk=pathlib.Path(os.environ['JAVA_HOME'])/'bin';jar=os.environ['ANDROID_JAR']
   subprocess.run([str(jdk/'javac'),'-encoding','UTF-8','-cp',jar,'-d',tmp,str(ROOT/'MaDucking.java'),str(ROOT/'MaLifecycle.java'),str(harness)],check=True,capture_output=True)
   env=dict(os.environ,OPENSTATION_PLUGIN_DIR=tmp)
   subprocess.run([str(jdk/'java'),'-cp',os.pathsep.join((tmp,jar)),'DuckingHarness'],check=True,env=env,capture_output=True)
if __name__=='__main__':unittest.main()
