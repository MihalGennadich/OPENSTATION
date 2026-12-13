import android.media.audiofx.DynamicsProcessing;
import java.io.*;
import java.net.*;
import java.nio.channels.*;
import java.nio.charset.StandardCharsets;
import java.util.*;
import java.util.concurrent.TimeUnit;
import org.json.*;

/** Plugin-owned, per-session attenuation. Never changes STREAM_MUSIC or session 0. */
public final class MaDucking {
    static final File DIR=new File(System.getenv("OPENSTATION_PLUGIN_DIR"));
    // Capture installed version once: old workers exit after upgrades, without
    // maintaining a second hardcoded version that can disable ducking.
    static final String VERSION=installedVersion();
    static String installedVersion() {
        try{return new JSONObject(read(new File(DIR,"plugin.json"),256*1024)).getString("version");}
        catch(Exception e){return "unavailable";}
    }
    static final Object stateSignal=new Object(), observerSignal=new Object(), discoverySignal=new Object();
    static volatile long focusGeneration=0;
    static long statusReads=0, configurationReads=0, sessionScans=0, gainWrites=0;
    static boolean voiceActive(){return dialogActive||speech||playbackActive;}
    static long observerDelay(boolean active){return active?100:2000;}
    static long rampDelay(float gain,float target){return gain==target?1000:20;}
    static volatile boolean running=true, speech=false, dialogActive=false, playbackActive=false;
    static volatile String assistantState="idle";
    static volatile double reductionPercent=90;
    static float percentToDb(double percent) {
        if(!Double.isFinite(percent))percent=90;
        return (float)(20*Math.log10(1-Math.max(0,Math.min(99,percent))/100));
    }
    static boolean shouldDuck(boolean active,String state,boolean playing) {
        return playing||(active&&!state.equals("idle")&&!state.equals("error"));
    }
    static volatile long observerAt=0;
    static volatile Set<Integer> sessions=Collections.emptySet();
    static volatile String discovery="waiting", observer="waiting";
    static volatile float depth=-18;
    static volatile int attack=250,release=700;
    static volatile boolean configured=false;
    static String read(File f,int max)throws Exception {
        try(InputStream in=new FileInputStream(f)) {return readStream(in,max);}
    }
    static String readStream(InputStream in,int max)throws Exception {
        ByteArrayOutputStream b=new ByteArrayOutputStream();byte[] buf=new byte[4096];int n;
        while((n=in.read(buf))!=-1){if(b.size()+n>max)throw new IOException("too_large");b.write(buf,0,n);}
        return new String(b.toByteArray(),StandardCharsets.UTF_8);
    }
    static JSONObject object(Object... pairs)throws Exception {
        JSONObject o=new JSONObject();for(int i=0;i<pairs.length;i+=2)o.put((String)pairs[i],pairs[i+1]);return o;
    }
    static JSONObject configuration()throws Exception {
        // Installed state is written atomically by the host. Never log its contents.
        JSONObject root=new JSONObject(read(new File(DIR.getParentFile().getParentFile(),"state.json"),2*1024*1024));
        JSONArray all=root.getJSONArray("installed");
        for(int i=0;i<all.length();i++){
            JSONObject p=all.getJSONObject(i);
            if(p.optString("id").equals("music-assistant")&&p.optBoolean("enabled"))return p.optJSONObject("settings");
        }return null;
    }
    static boolean refreshConfiguration()throws Exception {
        configurationReads++;
        if(!DIR.isDirectory())return false;
        JSONObject manifest=new JSONObject(read(new File(DIR,"plugin.json"),256*1024));
        if(!VERSION.equals(manifest.optString("version")))return false;
        JSONObject c=configuration();
        if(c==null || !c.optBoolean("duck_enabled",false))return false;
        // Legacy dB setting is read only when the new percent setting is absent.
        double legacyDb=Math.max(-30,Math.min(-6,c.optDouble("duck_db",-18)));
        double percent=c.optDouble("duck_percent",100*(1-Math.pow(10,legacyDb/20)));
        reductionPercent=Double.isFinite(percent)?Math.max(0,Math.min(99,percent)):90;
        depth=percentToDb(reductionPercent);
        attack=Math.max(100,Math.min(1500,c.optInt("duck_attack_ms",250)));
        release=Math.max(200,Math.min(3000,c.optInt("duck_release_ms",700)));
        configured=true;return true;
    }
    static String command(String... argv)throws Exception {
        Process p=new ProcessBuilder(argv).redirectError(new File("/dev/null")).start();
        ByteArrayOutputStream b=new ByteArrayOutputStream();
        Thread reader=new Thread(()->{try(InputStream in=p.getInputStream()){byte[] buf=new byte[4096];int n;while((n=in.read(buf))!=-1){if(b.size()+n>1024*1024)break;b.write(buf,0,n);}}catch(Exception ignored){}});
        reader.setDaemon(true);reader.start();
        if(!p.waitFor(3000,TimeUnit.MILLISECONDS)){p.destroyForcibly();throw new IOException("discovery_timeout");}
        reader.join(200);if(reader.isAlive())throw new IOException("discovery_incomplete");
        if(p.exitValue()!=0)throw new IOException("discovery_failed");
        return new String(b.toByteArray(),StandardCharsets.UTF_8);
    }
    static Set<Integer> receiverPids() {
        Set<Integer> ids=new HashSet<>();File[] files=new File("/proc").listFiles();
        if(files==null)return ids;
        for(File f:files){
            if(!f.getName().matches("[0-9]+"))continue;
            try{
                String exe=new File(f,"exe").getCanonicalPath();String base=new File(exe).getName();
                // Explicit receiver allowlist: never select all root-owned audio or the voice daemon.
                if(base.equals("ya-shairport")||base.equals("shairport-sync"))ids.add(Integer.parseInt(f.getName()));
            }catch(Exception ignored){}
        }return ids;
    }
    static Set<Integer> parseSessions(String dump,Set<Integer> receivers) {
        Set<Integer> found=new HashSet<>();boolean output=false,tracks=false;
        for(String line:dump.split("\n")){
            if(line.startsWith("Output thread")){output=true;tracks=false;}
            if(line.startsWith("Input thread")){output=false;tracks=false;}
            if(line.contains("Effect Chains")||line.contains("Local log:"))tracks=false;
            if(output&&line.contains("Active Client Session")){tracks=true;continue;}
            if(!output||!tracks)continue;
            String[] cols=line.trim().split("\\s+");
            for(int i=0;i+2<cols.length;i++)if(cols[i].equals("yes")||cols[i].equals("no")){
                try{int pid=Integer.parseInt(cols[i+1]),session=Integer.parseInt(cols[i+2]);
                    if(cols[i].equals("yes")&&receivers.contains(pid)&&session>0)found.add(session);
                }catch(NumberFormatException ignored){}break;
            }
        }return found;
    }
    static Set<Integer> discover()throws Exception {
        sessionScans++;
        Set<Integer> pids=receiverPids();
        if(pids.size()!=1){discovery=pids.isEmpty()?"receiver_missing":"ambiguous_receivers";return Collections.emptySet();}
        Set<Integer> result=parseSessions(command("/system/bin/dumpsys","media.audio_flinger"),pids);
        discovery=result.isEmpty()?"no_active_receiver_session":"ready";return result;
    }
    static void observeSpeech()throws Exception {
        statusReads++;
        HttpURLConnection c=(HttpURLConnection)new URL("http://127.0.0.1:8080/api/status").openConnection();
        c.setConnectTimeout(300);c.setReadTimeout(300);c.setInstanceFollowRedirects(false);
        try{
            if(c.getResponseCode()!=200)throw new IOException("status_failed");
            JSONObject s;
            try(InputStream in=c.getInputStream()){s=new JSONObject(readStream(in,512*1024));}
            JSONObject a=s.optJSONObject("assistant"),audio=s.optJSONObject("audio");
            JSONObject engine=audio==null?null:audio.optJSONObject("engine");
            assistantState=a==null?"unavailable":a.optString("state");
            playbackActive=engine!=null&&engine.optBoolean("playingTts");
            dialogActive=a!=null&&shouldDuck(a.optBoolean("active"),assistantState,false);
            speech=playbackActive||(a!=null&&a.optBoolean("active")&&assistantState.equals("speaking"));
            observer="ready";observerAt=System.nanoTime();
        }finally{c.disconnect();}
    }
    static boolean runtimeReady=false;
    static void prepareRuntime()throws Exception {
        if(runtimeReady)return;
        if(android.os.Looper.myLooper()==null)android.os.Looper.prepareMainLooper();
        Class<?> thread=Class.forName("android.app.ActivityThread");
        java.lang.reflect.Method main=thread.getDeclaredMethod("systemMain");
        main.setAccessible(true);main.invoke(null);
        // Android 9 native AudioEffect dereferences a null operation package.
        // Initialize the app_process system application before entering JNI.
        Object name=thread.getMethod("currentOpPackageName").invoke(null);
        if(name==null)throw new IOException("missing_audio_operation_package");
        runtimeReady=true;
    }
    static DynamicsProcessing attach(int id)throws Exception {
        prepareRuntime();
        if(id<=0)throw new IllegalArgumentException("session_zero_forbidden");
        DynamicsProcessing.Config cfg=new DynamicsProcessing.Config.Builder(
            DynamicsProcessing.VARIANT_FAVOR_FREQUENCY_RESOLUTION,2,false,0,false,0,false,0,false).build();
        DynamicsProcessing effect=new DynamicsProcessing(0,id,cfg);
        try{effect.setInputGainAllChannelsTo(0);if(effect.setEnabled(true)!=0||!effect.getEnabled()||!effect.hasControl())throw new IOException("effect_not_controlled");return effect;}
        catch(Exception e){effect.release();throw e;}
    }
    static void publish(JSONObject s)throws Exception {
        File tmp=new File(DIR,"duck-status.tmp"),dest=new File(DIR,"duck-status.json");
        try(FileOutputStream out=new FileOutputStream(tmp)){out.write(s.toString().getBytes(StandardCharsets.UTF_8));}
        if(!tmp.renameTo(dest))throw new IOException("status_write_failed");
    }
    static float approach(float value,float target,long dt,int attackMs,int releaseMs,float db) {
        float delta=Math.abs(db)*dt/(target<value?attackMs:releaseMs);
        return target<value?Math.max(target,value-delta):Math.min(target,value+delta);
    }
    static void daemon()throws Exception {
        try(RandomAccessFile file=new RandomAccessFile(new File(DIR,"duck.lock"),"rw");FileChannel channel=file.getChannel()){
            FileLock lock=channel.tryLock();if(lock==null)return;
            try{
                if(!refreshConfiguration())return;
                // The firmware publishes focus transitions by closing this file after
                // writing. Watch the directory so atomic file replacement also works.
                android.os.FileObserver focusEvents=new android.os.FileObserver(
                    "/data/local/openstation",android.os.FileObserver.CLOSE_WRITE|android.os.FileObserver.MOVED_TO) {
                    public void onEvent(int event,String path) {
                        if(!"assistant_duck".equals(path))return;
                        synchronized(observerSignal){focusGeneration++;observerSignal.notifyAll();}
                    }
                };
                focusEvents.startWatching();
                Thread monitor=new Thread(()->{
                    int failures=0;long configAt=0,seen=-1;
                    while(running){
                        long generation=focusGeneration;
                        boolean wasActive=voiceActive();
                        try{
                            long now=System.nanoTime();
                            if(now-configAt>5000000000L){
                                if(!refreshConfiguration()){running=false;break;}
                                configAt=now;
                            }
                            observeSpeech();failures=0;
                            // Event may precede the exported assistant state by a few ms.
                            if(generation!=seen) {
                                try {if(read(new File("/data/local/openstation/assistant_duck"),32).trim().equals("1"))dialogActive=true;}
                                catch(Exception ignored){}
                            }
                            if(wasActive!=voiceActive() || generation!=seen) {
                                synchronized(stateSignal){stateSignal.notifyAll();}
                                if(voiceActive())synchronized(discoverySignal){discoverySignal.notifyAll();}
                            }
                        }catch(Exception e){observer="unavailable";if(++failures>=20){running=false;break;}}
                        seen=generation;
                        try{synchronized(observerSignal){if(focusGeneration==seen)observerSignal.wait(observerDelay(voiceActive()));}}
                        catch(InterruptedException e){break;}
                    }
                    synchronized(stateSignal){stateSignal.notifyAll();}
                },"ma-duck-observer");monitor.setDaemon(true);monitor.start();
                Thread discoveryThread=new Thread(()->{
                    int failures=0;
                    while(running){try{
                        Set<Integer> next=discover();failures=0;
                        if(!next.equals(sessions)){sessions=next;synchronized(stateSignal){stateSignal.notifyAll();}}
                    }catch(Exception e){
                        discovery="unavailable";
                        if(++failures>=3){sessions=Collections.emptySet();synchronized(stateSignal){stateSignal.notifyAll();}}
                    }
                        try{synchronized(discoverySignal){discoverySignal.wait(sessions.isEmpty()?3000:10000);}}
                        catch(InterruptedException e){break;}}
                },"ma-duck-discovery");discoveryThread.setDaemon(true);discoveryThread.start();
                Map<Integer,DynamicsProcessing> effects=new HashMap<>();
                Map<Integer,Long> retries=new HashMap<>();
                float gain=0;long last=System.nanoTime(),lastStatus=0,lastDucking=0;float publishedGain=Float.NaN;String effectError="";
                try{
                    while(running){
                        long now=System.nanoTime(),dt=Math.min(100,(now-last)/1000000);last=now;
                        Set<Integer> ids=sessions;boolean attached=false;
                        for(Integer id:new HashSet<>(effects.keySet()))if(!ids.contains(id)){
                            DynamicsProcessing effect=effects.remove(id);try{effect.setInputGainAllChannelsTo(0);}catch(Exception ignored){}effect.release();
                        }
                        for(Integer id:ids)if(!effects.containsKey(id)&&now>=retries.getOrDefault(id,0L)){
                            try{effects.put(id,attach(id));attached=true;effectError="";}catch(Exception e){effectError="effect_attach_failed";retries.put(id,now+10000000000L);}
                        }
                        boolean observed=(dialogActive||speech||playbackActive)&&now-observerAt<3000000000L;
                        if(observed)lastDucking=now;
                        // Keep the voice tail and short playback gaps quiet; never tie
                        // audible completion to cloud response/session completion.
                        boolean ducking=observed||(lastDucking!=0&&now-lastDucking<800000000L);
                        float target=ducking?depth:0;
                        float nextGain=approach(gain,target,dt,attack,release,depth);
                        if(nextGain!=gain || (attached&&nextGain!=0))
                            for(DynamicsProcessing effect:effects.values()){effect.setInputGainAllChannelsTo(nextGain);gainWrites++;}
                        gain=nextGain;
                        if(now-lastStatus>1000000000L||(gain!=publishedGain&&now-lastStatus>50000000L)){
                            JSONArray active=new JSONArray();for(Integer id:effects.keySet())active.put(id);
                            publish(object("version",VERSION,"pid",android.os.Process.myPid(),"heartbeat_ms",System.currentTimeMillis(),
                                "running",true,"speech",speech,"dialog_active",dialogActive,"playback_active",playbackActive,"ducking",ducking,"assistant_state",assistantState,
                                "reduction_percent",reductionPercent,"remaining_percent",100*Math.pow(10,gain/20),"gain_db",gain,"target_db",target,"sessions",active,
                                "discovery",discovery,"observer",observer,"error",effectError,
                                "status_reads",statusReads,"configuration_reads",configurationReads,"session_scans",sessionScans,"gain_writes",gainWrites,
                                "readback_db",effects.isEmpty()?JSONObject.NULL:effects.values().iterator().next().getInputGainByChannelIndex(0)));lastStatus=now;publishedGain=gain;
                        }
                        // Keep the release tail responsive; settled idle has no 50 Hz loop.
                        long waitMs=(gain!=target || (lastDucking!=0&&now-lastDucking<800000000L))?20:rampDelay(gain,target);
                        synchronized(stateSignal){stateSignal.wait(waitMs);}
                    }
                }finally{
                    running=false;focusEvents.stopWatching();
                    synchronized(observerSignal){observerSignal.notifyAll();}
                    synchronized(discoverySignal){discoverySignal.notifyAll();}
                    // Smooth restoration on disable; release removes attenuation even after process death.
                    while(gain<0){gain=approach(gain,0,20,attack,release,depth);for(DynamicsProcessing e:effects.values())try{e.setInputGainAllChannelsTo(gain);}catch(Exception ignored){}Thread.sleep(20);}
                    for(DynamicsProcessing e:effects.values())e.release();
                    if(DIR.isDirectory())publish(object("running",false,"gain_db",0,"heartbeat_ms",System.currentTimeMillis()));
                }
            }finally{lock.release();}
        }
    }
    public static void main(String[] argv){
        try{
            String action=argv.length==0?"status":argv[0];
            if(action.equals("receiver_status")){System.out.println(MaLifecycle.status());return;}
            if(action.equals("maintain")){MaLifecycle.ensure();action="ensure";}
            if(action.equals("daemon")){daemon();return;}
            if(action.equals("ensure")){
                if(!refreshConfiguration()){System.out.println("{\"ok\":true,\"enabled\":false}");return;}
                try(RandomAccessFile f=new RandomAccessFile(new File(DIR,"duck.lock"),"rw");FileChannel ch=f.getChannel()){
                    FileLock lock=ch.tryLock();if(lock!=null){lock.release();
                        String runtime=new File("/system/bin/app_process64").canExecute()?"/system/bin/app_process64":"/system/bin/app_process";
                        ProcessBuilder pb=new ProcessBuilder(runtime,"/system/bin","MaDucking","daemon");
                        pb.environment().put("CLASSPATH",new File(DIR,"plugin.jar").getPath());
                        pb.environment().remove("OPENSTATION_SETTINGS_JSON");pb.environment().remove("OPENSTATION_ARGS_JSON");
                        pb.redirectInput(new File("/dev/null")).redirectOutput(new File("/dev/null")).redirectError(new File("/dev/null")).start();
                    }
                }System.out.println("{\"ok\":true,\"requested\":true}");return;
            }
            if(action.equals("status")){
                File f=new File(DIR,"duck-status.json");
                JSONObject s=f.exists()?new JSONObject(read(f,16384)):object("running",false);
                if(System.currentTimeMillis()-s.optLong("heartbeat_ms",0)>3000)s.put("running",false);
                s.put("ok",true);System.out.println(s);return;
            }
            throw new IOException("unknown_action");
        }catch(Throwable e){System.out.println("{\"ok\":false,\"error\":\"ducking_failed\",\"type\":\""+e.getClass().getSimpleName()+"\"}");System.exit(1);}
    }
}
