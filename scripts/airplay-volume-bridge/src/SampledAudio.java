package ya.station.airplay.volume;

import java.io.IOException;

/** Keeps slow Binder reads off the receiver's 500 ms request path.
 * Only observed values are cached; SET is acknowledged after a real readback.
 */
public final class SampledAudio implements VolumeProtocol.Audio, AutoCloseable {
 private static final long MAX_AGE_NS=1500000000L, SET_TIMEOUT_NS=350000000L;
 private final VolumeProtocol.Audio source;
 private final int minimum,maximum;
 private int value,target=-1;
 private volatile long observed;
 private boolean closed;
 private volatile boolean setting;
 private Exception failure;

 public SampledAudio(VolumeProtocol.Audio source)throws Exception{
  this.source=source;
  minimum=source.min();maximum=source.max();
  if(minimum!=0||maximum!=100)throw new IOException("unsupported volume range");
  value=source.get();validate(value);observed=System.nanoTime();
  Thread worker=new Thread(new Runnable(){public void run(){sample();}},"volume-sampler");
  worker.setDaemon(true);worker.start();
 }
 private static void validate(int n)throws IOException{if(n<0||n>100)throw new IOException("invalid volume");}
 private void check()throws Exception{
  if(failure!=null)throw failure;
  if(closed)throw new IOException("volume sampler closed");
  if(System.nanoTime()-observed>MAX_AGE_NS)throw new IOException("volume observation expired");
 }
 public synchronized int min()throws Exception{check();return minimum;}
 public synchronized int max()throws Exception{check();return maximum;}
 public synchronized int get()throws Exception{check();return value;}
 public synchronized void set(int n)throws Exception{
  check();validate(n);
  if(setting)throw new IOException("concurrent volume set");
  setting=true;target=n;notifyAll();
  long end=System.nanoTime()+SET_TIMEOUT_NS;
  while(setting&&failure==null&&!closed){
   long left=end-System.nanoTime();
   if(left<=0){closed=true;notifyAll();throw new IOException("volume set deadline; outcome unknown");}
   wait(Math.max(1,left/1000000));
  }
  check();
  if(value!=n)throw new IOException("volume set readback mismatch");
 }
 private void sample(){
  try{
   for(;;){
    int requested;
    synchronized(this){
     if(!setting&&!closed)wait(100);
     if(closed)return;
     requested=target;target=-1;
    }
    if(requested>=0)source.set(requested);
    int actual=source.get();validate(actual);
    synchronized(this){
     if(closed)return;
     value=actual;observed=System.nanoTime();
     if(requested>=0)setting=false;
     notifyAll();
    }
   }
  }catch(Exception e){synchronized(this){failure=e;notifyAll();}}
 }
 public synchronized void close(){closed=true;notifyAll();}
 public String diagnosticSnapshot(){return " sample_age_ms="+((System.nanoTime()-observed)/1000000)+" set_pending="+setting;}
}
