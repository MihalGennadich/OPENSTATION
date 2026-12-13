import java.io.*;
import java.net.*;
import java.nio.channels.*;
import java.nio.charset.StandardCharsets;
import org.json.*;

/** Opt-in, once-per-boot startup of the installed local receiver. Never plays media. */
public final class MaLifecycle {
 static final File DIR=MaDucking.DIR;
 static final File STATE=new File(DIR,"receiver-startup.json");
 static String boot()throws Exception {
  String id=MaDucking.read(new File("/proc/sys/kernel/random/boot_id"),128).trim();
  if(!id.matches("[0-9a-f-]{36}"))throw new IOException("invalid_boot_id");return id;
 }
 static JSONObject state(String boot)throws Exception {
  JSONObject s=STATE.exists()?new JSONObject(MaDucking.read(STATE,16384)):new JSONObject();
  return boot.equals(s.optString("boot_id"))?s:MaDucking.object("boot_id",boot,"attempts",0,"complete",false);
 }
 static boolean due(boolean enabled,boolean complete,int attempts,long last,long now) {
  return enabled&&!complete&&attempts<3&&(attempts==0||now-last>=(attempts==1?30000:120000));
 }
 static boolean enabled()throws Exception {
  JSONObject c=MaDucking.configuration();return c!=null&&c.optBoolean("airplay_autostart",false);
 }
 static long now(){return System.nanoTime()/1000000;}
 static void save(JSONObject s)throws Exception {
  File tmp=new File(DIR,"receiver-startup.tmp");
  try(FileOutputStream out=new FileOutputStream(tmp)){out.write(s.toString().getBytes(StandardCharsets.UTF_8));}
  if(!tmp.renameTo(STATE))throw new IOException("state_write_failed");
 }
 static JSONObject local(JSONObject body)throws Exception {
  HttpURLConnection c=(HttpURLConnection)new URL("http://127.0.0.1:8080/api/music/receivers").openConnection();
  c.setConnectTimeout(1500);c.setReadTimeout(30000);c.setInstanceFollowRedirects(false);
  try{
   if(body!=null){c.setRequestMethod("POST");c.setDoOutput(true);c.setRequestProperty("Content-Type","application/json");
    try(OutputStream out=c.getOutputStream()){out.write(body.toString().getBytes(StandardCharsets.UTF_8));}}
   int code=c.getResponseCode();
   if(code!=200)throw new IOException("receiver_http_"+code);
   try(InputStream in=c.getInputStream()){return new JSONObject(MaDucking.readStream(in,65536));}
  }finally{c.disconnect();}
 }
 static void ensure()throws Exception {
  if(!enabled())return;
  JSONObject s=state(boot());
  if(!due(true,s.optBoolean("complete"),s.optInt("attempts"),s.optLong("last_attempt_ms"),now()))return;
  String runtime=new File("/system/bin/app_process64").canExecute()?"/system/bin/app_process64":"/system/bin/app_process";
  ProcessBuilder pb=new ProcessBuilder(runtime,"/system/bin","MaLifecycle","run");
  pb.environment().put("CLASSPATH",new File(DIR,"plugin.jar").getPath());
  pb.environment().remove("OPENSTATION_SETTINGS_JSON");pb.environment().remove("OPENSTATION_ARGS_JSON");
  pb.redirectInput(new File("/dev/null")).redirectOutput(new File("/dev/null")).redirectError(new File("/dev/null")).start();
 }
 static void run()throws Exception {
  try(RandomAccessFile file=new RandomAccessFile(new File(DIR,"receiver-startup.lock"),"rw");FileChannel ch=file.getChannel()){
   FileLock lock=ch.tryLock();if(lock==null)return;
   try{
    JSONObject s=state(boot());
    if(!due(enabled(),s.optBoolean("complete"),s.optInt("attempts"),s.optLong("last_attempt_ms"),now()))return;
    s.put("attempts",s.optInt("attempts")+1);s.put("last_attempt_ms",now());s.put("state","checking");save(s);
    try{
     JSONObject receiver=local(null).optJSONObject("airplay");
     if(receiver==null||!receiver.optBoolean("installed")){
      s.put("state","not_installed");s.put("complete",true);
     }else if(receiver.optString("state").equals("unsupported")){
      s.put("state","unsupported");s.put("complete",true);
     }else if(receiver.optString("state").equals("running")){
      s.put("state","already_running");s.put("complete",true);
     }else if(!enabled()){s.put("state","disabled");}
     else{
      JSONObject result=local(MaDucking.object("receiver","airplay","action","start"));
      boolean ok=result.optBoolean("ok")&&result.optString("state").equals("running");
      s.put("state",ok?"started":"start_failed");s.put("complete",ok);
     }
    }catch(Exception e){s.put("state","check_or_start_failed");s.put("error",e.getClass().getSimpleName());}
    save(s);
   }finally{lock.release();}
  }
 }
 static JSONObject status()throws Exception {
  JSONObject s=state(boot());s.put("enabled",enabled());s.put("ok",true);return s;
 }
 public static void main(String[] argv)throws Exception {if(argv.length==1&&argv[0].equals("run"))run();}
}
