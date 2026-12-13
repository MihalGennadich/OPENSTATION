package ya.station.airplay.volume;
import android.net.*;
import java.io.*;
/* Direct child of receiver; no APK, Android Service, receiver or global hooks. */
public final class VolumeService {
 private static volatile String phase="bootstrap";
 private static volatile long deadline=System.nanoTime()+4000000000L;
 private static volatile SampledAudio sampled;
 private static String diagnosticSnapshot(){SampledAudio a=sampled;return " uptime_ms="+(System.nanoTime()/1000000)+VolumeDiagnostics.snapshot()+(a==null?"":a.diagnosticSnapshot());}
 public static void main(String[]args){
  Thread watchdog=new Thread(new Runnable(){public void run(){for(;;){if(System.nanoTime()>deadline){VolumeDiagnostics.report("YA_VOLUME watchdog phase="+phase+diagnosticSnapshot());Runtime.getRuntime().halt(74);}try{Thread.sleep(20);}catch(InterruptedException e){return;}}}},"volume-watchdog");watchdog.setDaemon(true);watchdog.start();
  int result=0;
  try{
   if(args.length!=2||!args[0].matches("ya-airplay-volume-v14-[0-9]+"))throw new IOException("arguments");
   int parent=Integer.parseInt(args[1]);
   if(android.os.Process.myUid()!=0)throw new SecurityException("root required");
   LocalServerSocket server=new LocalServerSocket(args[0]);
   try{
    boolean served=false;
    while(!served){
     try(LocalSocket socket=server.accept()){
      Credentials peer=socket.getPeerCredentials();
      if(!VolumeProtocol.authorized(peer.getUid(),peer.getPid(),android.os.Process.myUid(),parent))continue;
      served=true;VolumeProtocol.Io io=new AndroidSocketIo(socket.getFileDescriptor());
      phase="binder_init";SampledAudio audio=new SampledAudio(new BinderAudio());sampled=audio;
      try{
      for(;;){phase="read";deadline=System.nanoTime()+1500000000L;String line=VolumeProtocol.readLine(io);if(line==null)break;
       phase="audio";deadline=System.nanoTime()+800000000L;String response=VolumeProtocol.command(line,audio);phase="write";VolumeProtocol.write(io,response);
      }
      }finally{audio.close();}
     }
    }
   }finally{server.close();}
  }catch(Exception e){Throwable cause=e;for(int i=0;i<8&&cause.getCause()!=null;i++)cause=cause.getCause();
   int errno=cause instanceof android.system.ErrnoException?((android.system.ErrnoException)cause).errno:0;
   VolumeDiagnostics.report("YA_VOLUME bridge_failed phase="+phase+" class="+cause.getClass().getSimpleName()+" errno="+errno+" reason="+VolumeDiagnostics.reason(e)+diagnosticSnapshot());result=70;}
  // Binder thread pool must not leave a root orphan after main returns.
  Runtime.getRuntime().halt(result);
 }
}
