package ya.station.airplay.volume;
import java.io.*;
import java.nio.charset.StandardCharsets;

/** Counters only on the hot path. Formatting and output happen only on failure. */
public final class VolumeDiagnostics {
 private static volatile String operation="none";
 private static volatile long started,lastNanos,maxNanos,calls;
 private static final File JOURNAL=new File("/data/local/tmp/ya-airplay/run/volume-errors.log");
 private static final int LIMIT=65536;
 public static synchronized void report(String event){
  String line="wall_ms="+System.currentTimeMillis()+" "+event;
  System.err.println(line);
  try{append(JOURNAL,line);}catch(IOException e){System.err.println("YA_VOLUME diagnostic_journal_unavailable class="+e.getClass().getSimpleName());}
 }
 static void append(File file,String line)throws IOException{
  // Error-only bounded journal, independent of the receiver's verbose log cap.
  if(line.length()>1024)line=line.substring(0,1024);
  byte[] bytes=(line.replace('\n',' ').replace('\r',' ')+"\n").getBytes(StandardCharsets.UTF_8);
  if(file.length()+bytes.length>LIMIT){
   File previous=new File(file.getPath()+".previous");
   if(previous.exists()&&!previous.delete())throw new IOException("journal rotation");
   if(!file.renameTo(previous))throw new IOException("journal rotation");
  }
  try(FileOutputStream out=new FileOutputStream(file,true)){out.write(bytes);}
 }
 public static void begin(String op){operation=op;started=System.nanoTime();}
 public static void end(){
  long elapsed=System.nanoTime()-started;
  lastNanos=elapsed;if(elapsed>maxNanos)maxNanos=elapsed;calls++;started=0;
 }
 public static String snapshot(){
  long start=started;
  return " binder_op="+operation+" binder_busy="+(start!=0)
   +" binder_ms="+((start!=0?System.nanoTime()-start:lastNanos)/1000000)
   +" binder_max_ms="+(maxNanos/1000000)+" binder_calls="+calls;
 }
 public static String reason(Throwable error){
  // Only fixed messages from our own code. Never log arbitrary Binder payloads.
  for(int i=0;i<8&&error!=null;i++,error=error.getCause()){
   String m=error.getMessage();if(m==null)continue;
   switch(m){
    case "volume observation expired":return "observation_expired";
    case "volume set deadline; outcome unknown":return "set_deadline_unknown";
    case "volume set readback mismatch":return "set_readback_mismatch";
    case "volume sampler closed":return "sampler_closed";
    case "concurrent volume set":return "concurrent_set";
    case "audio unavailable":return "audio_unavailable";
    case "audio died":return "audio_service_died";
    case "invalid volume":return "invalid_volume";
    case "unsupported volume range":case "unsupported range":return "unsupported_range";
    case "request deadline":return "request_deadline";
    case "response deadline":return "response_deadline";
    case "partial line":return "partial_request";
    case "response EOF":return "response_eof";
    default:break;
   }
  }
  return "unclassified";
 }
 private VolumeDiagnostics(){}
}
