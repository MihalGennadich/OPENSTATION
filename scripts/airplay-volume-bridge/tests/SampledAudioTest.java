import ya.station.airplay.volume.*;
import java.io.IOException;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

public class SampledAudioTest {
 static final class Source implements VolumeProtocol.Audio {
  volatile int value=20, reads, writes;
  volatile boolean fail,ignoreSet;
  volatile CountDownLatch entered,release;
  public int min(){return 0;} public int max(){return 100;}
  public int get()throws Exception{
   reads++;
   CountDownLatch gate=release;
   if(gate!=null){entered.countDown();gate.await();}
   if(fail)throw new IOException("binder died");
   return value;
  }
  public void set(int n){writes++;if(!ignoreSet)value=n;}
  void block(){entered=new CountDownLatch(1);release=new CountDownLatch(1);}
 }
 static void require(boolean ok,String message){if(!ok)throw new AssertionError(message);}
 interface Action{void run()throws Exception;}
 static void fails(Action action)throws Exception{
  try{action.run();}catch(IOException expected){return;}
  throw new AssertionError("Expected failure");
 }
 public static void main(String[] args)throws Exception{
  Source slow=new Source();
  try(SampledAudio audio=new SampledAudio(slow)){
   slow.block();require(slow.entered.await(1,TimeUnit.SECONDS),"sampler started");
   Thread.sleep(750);
   long start=System.nanoTime();
   require(VolumeProtocol.command("G 1",audio).equals("V 1 1 20 0 100\n"),"actual cached value");
   require(System.nanoTime()-start<100000000,"GET must not wait on Binder");
   require(slow.writes==0,"GET must not write volume");
   Thread.sleep(850);
   fails(()->audio.get()); // Repeated GET must not refresh observation age.
   slow.release.countDown();
  }
  Source source=new Source();
  try(SampledAudio audio=new SampledAudio(source)){
   require(VolumeProtocol.command("S 2 0",audio).equals("V 1 2 0 0 100\n"),"confirmed mute");
   require(source.value==0&&source.writes==1,"real SET");
   source.ignoreSet=true;
   fails(()->VolumeProtocol.command("S 3 45",audio));
  }
  Source stuck=new Source();
  try(SampledAudio audio=new SampledAudio(stuck)){
   stuck.block();require(stuck.entered.await(1,TimeUnit.SECONDS),"blocked read");
   long start=System.nanoTime();fails(()->audio.set(0));
   require(System.nanoTime()-start<500000000,"bounded SET timeout");
   stuck.release.countDown();Thread.sleep(100);
   require(stuck.writes==0,"timed out queued SET must not execute later");
   fails(()->audio.get());
  }
  Source dead=new Source();
  try(SampledAudio audio=new SampledAudio(dead)){
   dead.fail=true;Thread.sleep(200);fails(()->audio.get());
  }
  System.out.println("PASS: slow reads, freshness expiry, confirmed SET/mute, mismatch, timeout, no late SET, Binder failure");
 }
}
