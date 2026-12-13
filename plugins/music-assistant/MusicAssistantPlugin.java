import java.io.*;
import java.net.*;
import java.nio.charset.StandardCharsets;
import org.json.*;

/** Standalone plugin process. No OpenStation firmware dependencies. */
public final class MusicAssistantPlugin {
    static JSONObject settings, args;
    static final int MAX_RESPONSE = 2 * 1024 * 1024;
    static final int MAX_OUTPUT = 12000; // shell runner cap is 16384 bytes
    static long DEADLINE = System.nanoTime() + 20000000000L;
    static int remaining() throws Failure {
        long ms=(DEADLINE-System.nanoTime())/1000000L;
        if(ms<=0)throw new Failure("timeout_outcome_unknown");
        return (int)Math.min(14000,ms);
    }
    static class Failure extends Exception {
        final String code;
        Failure(String code) { super(code); this.code = code; }
    }
    static String required(JSONObject o, String key) throws Exception {
        String s = o.optString(key, "").trim();
        if (s.isEmpty()) throw new Failure("missing_" + key);
        if (s.length() > 2048) throw new Failure("invalid_" + key);
        return s;
    }
    static JSONObject obj(Object... pairs) throws Exception {
        JSONObject o = new JSONObject();
        for (int i=0;i<pairs.length;i+=2) o.put((String)pairs[i],pairs[i+1]);
        return o;
    }
    static Object api(String command, JSONObject params) throws Exception {
        URL url;
        try { url = new URL(required(settings,"api_url")); }
        catch (MalformedURLException e) { throw new Failure("invalid_api_url"); }
        if (!(url.getProtocol().equals("http") || url.getProtocol().equals("https")) || url.getUserInfo()!=null)
            throw new Failure("invalid_api_url");
        String token = required(settings,"token");
        if (token.contains("\r") || token.contains("\n")) throw new Failure("invalid_token");
        HttpURLConnection c = (HttpURLConnection)url.openConnection();
        c.setInstanceFollowRedirects(false); // never forward credentials to redirects
        c.setConnectTimeout(Math.min(4000,remaining())); c.setReadTimeout(remaining());
        c.setRequestMethod("POST"); c.setDoOutput(true);
        c.setRequestProperty("Content-Type","application/json");
        c.setRequestProperty("Authorization","Bearer "+token);
        byte[] body=obj("command",command,"args",params).toString().getBytes(StandardCharsets.UTF_8);
        c.setFixedLengthStreamingMode(body.length);
        try {
            try(OutputStream out=c.getOutputStream()){out.write(body);}
            int status=c.getResponseCode();
            if(status<200 || status>=300) throw new Failure("http_"+status);
            ByteArrayOutputStream all = new ByteArrayOutputStream();
            try(InputStream in=c.getInputStream()) {
                byte[] block=new byte[8192]; int n;
                while(true) {
                    c.setReadTimeout(remaining()); n=in.read(block); if(n==-1)break;
                    if(all.size()+n>MAX_RESPONSE) throw new Failure("response_too_large");
                    all.write(block,0,n);
                }
            }
            Object result;
            try { result=new JSONTokener(new String(all.toByteArray(),StandardCharsets.UTF_8)).nextValue(); }
            catch(JSONException e){throw new Failure("invalid_json");}
            if(result instanceof JSONObject){
                JSONObject o=(JSONObject)result;
                if((o.has("error")&&!o.isNull("error")) || (o.has("error_code")&&!o.isNull("error_code")) ||
                   (o.has("success")&&!o.optBoolean("success")) || (o.has("ok")&&!o.optBoolean("ok")))
                    throw new Failure("ma_api_error");
            }
            return result;
        } finally { c.disconnect(); }
    }
    static String shortText(String value) { return value.length()>200?value.substring(0,200):value; }
    static void copy(JSONObject to,JSONObject from,String... keys)throws Exception {
        for(String key:keys)if(from.has(key)&&!from.isNull(key)) {
            Object value=from.get(key);
            if(value instanceof String)value=shortText((String)value);
            if(value instanceof String || value instanceof Number || value instanceof Boolean)to.put(key,value);
        }
    }
    static JSONObject media(JSONObject m)throws Exception {
        JSONObject o=new JSONObject();
        copy(o,m,"item_id","provider","name","media_type","favorite","duration","available","is_playable");
        // Identity must be exact, never truncate a URI or ID into a different resource.
        for(String k:new String[]{"uri","item_id","provider"})if(m.has(k)){
            String v=m.optString(k);if(v.length()>2048)throw new Failure("identity_too_large");o.put(k,v);
        }
        JSONArray artists=m.optJSONArray("artists"),names=new JSONArray();
        if(artists!=null)for(int i=0;i<Math.min(artists.length(),3);i++) {
            JSONObject a=artists.optJSONObject(i);if(a!=null)names.put(shortText(a.optString("name")));
        }
        o.put("artists",names);return o;
    }
    static JSONObject compactQueue(Object raw)throws Exception {
        if(raw==JSONObject.NULL)return obj("active",false);
        if(!(raw instanceof JSONObject))throw new Failure("unexpected_queue_response");
        JSONObject q=(JSONObject)raw,o=new JSONObject();
        copy(o,q,"active","available","state","items","elapsed_time","current_index","shuffle_enabled","repeat_mode");
        if(q.has("queue_id"))o.put("queue_id",required(q,"queue_id"));
        JSONObject item=q.optJSONObject("current_item");
        if(item!=null){JSONObject mi=item.optJSONObject("media_item");
            o.put("current_item",obj("queue_item_id",item.optString("queue_item_id"),"name",shortText(item.optString("name")),"media_item",mi==null?JSONObject.NULL:media(mi)));}
        return o;
    }
    static JSONObject status()throws Exception {
        return compactQueue(api("player_queues/get_active_queue",obj("player_id",required(settings,"player_id"))));
    }
    static Object favorite(JSONObject item)throws Exception {
        if(!item.has("favorite"))throw new Failure("favorite_state_unavailable");
        Object value=item.get("favorite");
        if(value!=JSONObject.NULL && !(value instanceof Boolean))throw new Failure("favorite_state_unavailable");
        return value;
    }
    static JSONObject ratingResult(JSONObject item,String uri,boolean changed,boolean nativeRatings)throws Exception {
        Object value=favorite(item);
        return obj("accepted",true,"confirmed",true,"changed",changed,"favorite",value,"favorite_known",true,
            "rating",Boolean.TRUE.equals(value)?"liked":Boolean.FALSE.equals(value)&&nativeRatings?"disliked":"unrated",
            "uri",uri,"library_item_id","library".equals(item.optString("provider"))?required(item,"item_id"):JSONObject.NULL);
    }
    static JSONObject rate(String action)throws Exception { return rate(action,null); }
    static JSONObject rate(String action,JSONObject pinnedQueue)throws Exception {
        // Resolve once. A queue advance during the API request must never rate a different track.
        String uri;
        if(action.equals("unlike") && args.has("library_item_id") && !args.optString("library_item_id").isEmpty()){
            String id=required(args,"library_item_id");
            if(!id.matches("[0-9]+"))throw new Failure("invalid_library_item_id");
            uri="library://track/"+id;
        }else{
            JSONObject q=pinnedQueue==null?status():pinnedQueue,cur=q.optJSONObject("current_item"),item=cur==null?null:cur.optJSONObject("media_item");
            if(!q.optBoolean("active",false)||item==null)throw new Failure("no_current_track");
            if(!"track".equals(item.optString("media_type")))throw new Failure("current_item_not_track");
            uri=required(item,"uri");
        }
        boolean nativeRatings=true;
        if(!action.equals("like")){
            String version=required((JSONObject)api("info",new JSONObject()),"server_version");
            java.util.regex.Matcher v=java.util.regex.Pattern.compile("^(\\d+)\\.(\\d+)(?:\\.|$)").matcher(version);
            if(!v.find())throw new Failure("unsupported_ma_version");
            int major=Integer.parseInt(v.group(1)),minor=Integer.parseInt(v.group(2));
            nativeRatings=major>2||(major==2&&minor>=11);
            if(!nativeRatings && !(action.equals("unlike")&&major==2&&minor==10))
                throw new Failure("native_ratings_require_ma_2_11");
        }
        JSONObject before=(JSONObject)api("music/item_by_uri",obj("uri",uri));
        Object previous=favorite(before);
        // Removing a like must not erase a dislike, and vice versa.
        if((action.equals("unlike")&&!Boolean.TRUE.equals(previous)) ||
           (action.equals("undislike")&&!Boolean.FALSE.equals(previous)))
            return ratingResult(before,uri,false,nativeRatings);
        Object target=action.equals("like")?Boolean.TRUE:action.equals("dislike")?Boolean.FALSE:
            nativeRatings?JSONObject.NULL:Boolean.FALSE;
        if(target.equals(previous)&&(!action.equals("like")||"library".equals(before.optString("provider"))))
            return ratingResult(before,uri,false,nativeRatings);
        String command="music/favorites/set_item";
        JSONObject params=obj("item",uri,"favorite",target);
        if(action.equals("like")){command="music/favorites/add_item";params=obj("item",uri);}
        else if(!nativeRatings){
            if(!"library".equals(before.optString("provider")))throw new Failure("not_library_track");
            command="music/favorites/remove_item";params=obj("media_type","track","library_item_id",required(before,"item_id"));
        }
        long overall=DEADLINE;
        try{
            DEADLINE=overall-4000000000L;
            api(command,params);
        }catch(Exception e){
            // A lost response can follow a successful write. Reconcile, never repeat the write.
            if(!uncertainPlaybackFailure(e))throw e;
        }finally{DEADLINE=overall;}
        for(int attempt=0;attempt<3&&System.nanoTime()+200000000L<overall;attempt++){
            try{
                DEADLINE=Math.min(overall,System.nanoTime()+1200000000L);
                JSONObject fresh=(JSONObject)api("music/item_by_uri",obj("uri",uri));
                if(target.equals(favorite(fresh)) && (!Boolean.TRUE.equals(target)||"library".equals(fresh.optString("provider"))))
                    return ratingResult(fresh,uri,true,nativeRatings);
            }catch(Exception ignored){}finally{DEADLINE=overall;}
            if(attempt<2)Thread.sleep(150);
        }
        return obj("ok",false,"accepted",true,"confirmed",false,"uri",uri,
            "error","MA не подтвердил сохранение оценки. Результат неизвестен; повторно команду не отправляю.",
            "code","favorite_not_confirmed","retry_mutation",false);
    }
    static JSONObject dislikeIncomplete(JSONObject rating,String reason)throws Exception {
        rating.put("ok",false);rating.put("confirmed",false);rating.put("rating_confirmed",true);
        rating.put("next_status",reason);rating.put("retry_mutation",false);
        rating.put("error","Дизлайк сохранён, но переключение на следующий трек не подтверждено.");
        rating.put("code","dislike_saved_next_unconfirmed");return rating;
    }
    static JSONObject dislikeComplete(JSONObject rating,String outcome)throws Exception {
        rating.put("rating_confirmed",true);rating.put("next_status",outcome);
        rating.put("confirmationText","Дизлайк поставлен");rating.put("retry_mutation",false);return rating;
    }
    static JSONObject dislike()throws Exception {
        JSONObject before=status(),item=before.optJSONObject("current_item");
        if(!before.optBoolean("active")||!before.optBoolean("available",true)||
           !"playing".equals(before.optString("state"))||item==null)throw new Failure("no_playing_track");
        String queueId=required(before,"queue_id"),itemId=required(item,"queue_item_id");
        long overall=DEADLINE;
        JSONObject rating;
        // Keep time for the queue guard, a single Next and read-only reconciliation.
        try { DEADLINE=overall-7000000000L;rating=rate("dislike",before); }
        finally { DEADLINE=overall; }
        if(!rating.optBoolean("confirmed")||!Boolean.FALSE.equals(rating.opt("favorite")))return rating;
        try {
            DEADLINE=Math.min(overall,System.nanoTime()+2000000000L);
            JSONObject now=status(),current=now.optJSONObject("current_item");
            if(!queueId.equals(now.optString("queue_id")))return dislikeIncomplete(rating,"queue_changed");
            if(!now.optBoolean("active")||!now.optBoolean("available",true)||
               !"playing".equals(now.optString("state"))||current==null)return dislikeIncomplete(rating,"not_playing");
            JSONObject media=current.optJSONObject("media_item");
            if(current.optString("queue_item_id").isEmpty()||media==null||media.optString("uri").isEmpty())
                return dislikeIncomplete(rating,"identity_unavailable");
            // The rated track may have ended while saving. Never skip its successor.
            if(!itemId.equals(current.optString("queue_item_id"))||!rating.optString("uri").equals(media.optString("uri")))
                return dislikeComplete(rating,"already_changed");
            DEADLINE=overall-3000000000L;
            try { api("player_queues/next",obj("queue_id",queueId)); }
            catch(Exception e) { if(!uncertainPlaybackFailure(e))return dislikeIncomplete(rating,"next_failed"); }
            long until=Math.min(overall,System.nanoTime()+3000000000L);
            for(int attempt=0;attempt<15&&System.nanoTime()+200000000L<until;attempt++) {
                try {
                    DEADLINE=Math.min(until,System.nanoTime()+800000000L);
                    if(newPlayback(before,status()))return dislikeComplete(rating,"advanced");
                }catch(Exception ignored){}
                if(System.nanoTime()+200000000L<until)Thread.sleep(150);
            }
            return dislikeIncomplete(rating,"next_unconfirmed");
        }catch(Exception e) { return dislikeIncomplete(rating,"queue_check_failed"); }
        finally { DEADLINE=overall; }
    }
    static boolean uncertainPlaybackFailure(Exception e) {
        if(e instanceof javax.net.ssl.SSLException)return false;
        if(e instanceof IOException)return true;
        if(e instanceof Failure){String c=((Failure)e).code;
            return c.equals("timeout_outcome_unknown")||c.matches("http_5[0-9][0-9]");}
        return false;
    }
    static boolean newPlayback(JSONObject before,JSONObject after) {
        JSONObject old=before.optJSONObject("current_item"),cur=after.optJSONObject("current_item");
        String oldId=old==null?"":old.optString("queue_item_id"),newId=cur==null?"":cur.optString("queue_item_id");
        return after.optBoolean("active")&&after.optBoolean("available",true)&&
            after.optString("state").equals("playing")&&!newId.isEmpty()&&!newId.equals(oldId)&&
            !after.optString("queue_id").isEmpty()&&
            (before.optString("queue_id").isEmpty()||before.optString("queue_id").equals(after.optString("queue_id")));
    }
    // A library track can play under its canonical URI or an explicit provider-instance mapping.
    // Never compare bare item_id values: unrelated providers may use the same ID.
    static void addTrackIdentities(java.util.Set<String> identities,JSONObject track) {
        if(!track.optString("media_type","track").equals("track"))return;
        String uri=track.optString("uri","");
        if(!uri.isEmpty()&&uri.length()<=2048)identities.add(uri);
        JSONArray mappings=track.optJSONArray("provider_mappings");
        if(mappings==null)return;
        for(int i=0;i<mappings.length();i++){
            JSONObject mapping=mappings.optJSONObject(i);if(mapping==null)continue;
            String provider=mapping.optString("provider_instance",""),id=mapping.optString("item_id","");
            if(provider.isEmpty()||id.isEmpty())continue;
            String mapped=provider+"://track/"+id;
            if(mapped.length()<=2048)identities.add(mapped);
        }
    }
    static boolean collectionPlayback(JSONObject after,java.util.Set<String> expected,
            java.util.Map<String,Boolean> resolved)throws Exception {
        JSONObject current=after.optJSONObject("current_item");
        JSONObject track=current==null?null:current.optJSONObject("media_item");
        if(track==null)return false;
        String uri=track.optString("uri","");
        if(uri.isEmpty()||uri.length()>2048)return false;
        if(expected.contains(uri))return true;
        Boolean known=resolved.get(uri);if(known!=null)return known;
        // Summary listings omit mappings. Resolve the observed alias read-only, within the
        // existing verification deadline, instead of guessing its library ID or replaying.
        Object raw=api("music/item_by_uri",obj("uri",uri));
        if(!(raw instanceof JSONObject))return false;
        java.util.Set<String> identities=new java.util.HashSet<>();
        addTrackIdentities(identities,(JSONObject)raw);
        boolean matches=!java.util.Collections.disjoint(expected,identities);
        resolved.put(uri,matches);return matches;
    }
    static JSONObject startPlayback(String uri)throws Exception { return startPlayback(uri,null); }
    static JSONObject startPlayback(Object media,Boolean shuffle)throws Exception {
        return startPlayback(media,shuffle,null);
    }
    static JSONObject startPlayback(Object media,Boolean shuffle,java.util.Set<String> expected)throws Exception {
        java.util.Map<String,Boolean> resolved=new java.util.HashMap<>();
        JSONObject before=status();
        JSONObject request=obj("queue_id",required(settings,"player_id"),"media",media,"option","replace");
        if(shuffle!=null)request.put("shuffle",shuffle);
        long overall=DEADLINE;
        try {
            // Reserve time for read-only reconciliation if the reply is lost.
            DEADLINE=overall-4000000000L;
            api("player_queues/play_media",request);
        }catch(Exception e){
            if(!uncertainPlaybackFailure(e))throw e;
        }finally{DEADLINE=overall;}
        // Never repeat play_media: a timeout may occur after MA started playback.
        long verifyUntil=Math.min(overall,System.nanoTime()+5000000000L);
        for(int attempt=0;attempt<20&&System.nanoTime()+200000000L<verifyUntil;attempt++){
            try{
                DEADLINE=Math.min(verifyUntil,System.nanoTime()+1500000000L);
                JSONObject after=status();
                if(newPlayback(before,after)&&(expected==null||collectionPlayback(after,expected,resolved)))
                    return obj("accepted",true,"confirmed",true,"reconciled",true);
            }catch(Exception ignored){}finally{DEADLINE=overall;}
            if(System.nanoTime()+200000000L<verifyUntil)Thread.sleep(200);
        }
        return obj("ok",false,"confirmed",false,"code","outcome_unconfirmed",
            "error","Не удалось подтвердить запуск. Музыка могла включиться; повторно команду не отправляю.",
            "retry_mutation",false);
    }
    static String queue()throws Exception {
        JSONObject q=status();
        if(!q.optBoolean("active",false))throw new Failure("no_active_queue");
        if(!q.optBoolean("available",true))throw new Failure("player_unavailable");
        return required(q,"queue_id");
    }
    static JSONArray compactList(JSONArray list, int limit)throws Exception {
        JSONArray out=new JSONArray();
        if(list!=null)for(int i=0;i<Math.min(list.length(),limit);i++){
            JSONObject m=list.optJSONObject(i);if(m!=null)out.put(media(m));
        }return out;
    }
    static int integer(String key,int fallback,int min,int max)throws Exception {
        if(!args.has(key))return fallback;
        Object v=args.get(key);double d;
        try{d=Double.parseDouble(String.valueOf(v));}catch(Exception e){throw new Failure("invalid_"+key);}
        if(Double.isNaN(d)||Double.isInfinite(d)||d!=Math.rint(d)||d<min||d>max)throw new Failure("invalid_"+key);
        return (int)d;
    }
    static String choice(String key,String fallback,String... allowed)throws Exception {
        String v=args.optString(key,fallback);
        if(!java.util.Arrays.asList(allowed).contains(v))throw new Failure("invalid_"+key);return v;
    }
    static boolean bool(String key)throws Exception {
        Object v=args.opt(key);if(v instanceof Boolean)return (Boolean)v;
        if("true".equals(v))return true;if("false".equals(v))return false;
        throw new Failure("invalid_"+key);
    }
    static String libraryId()throws Exception {
        String id=required(args,"playlist_id");if(!id.matches("[0-9]+"))throw new Failure("invalid_playlist_id");return id;
    }
    static JSONArray list(Object raw)throws Exception {
        if(raw instanceof JSONArray)return (JSONArray)raw;
        if(raw instanceof JSONObject&&((JSONObject)raw).optJSONArray("items")!=null)return ((JSONObject)raw).getJSONArray("items");
        throw new Failure("unexpected_list_response");
    }
    static JSONObject task(Object raw)throws Exception {
        if(!(raw instanceof JSONObject))throw new Failure("unexpected_task_response");
        JSONObject t=(JSONObject)raw,o=obj("accepted",true);copy(o,t,"id","status","progress");return o;
    }
    static JSONObject extension(String action)throws Exception {
        if(action.equals("sleep_timer")){
            String op=choice("operation","get","get","set","clear");
            JSONObject a=obj("player_id",required(settings,"player_id"));
            if(op.equals("set")){required(args,"seconds");a.put("seconds",integer("seconds",0,1,86400));}
            Object value=api("players/sleep_timer/"+op,a);if(value instanceof Number)value=((Number)value).longValue();return obj("operation",op,"expires_at",value,"accepted",!op.equals("get"));
        }
        if(action.equals("seek")){
            String mode=choice("mode","absolute","absolute","relative");required(args,"seconds");
            int seconds=integer("seconds",0,mode.equals("relative")?-86400:0,86400);
            JSONObject before=status();double expected=mode.equals("relative")?Math.max(0,before.optDouble("elapsed_time",0)+seconds):seconds;
            api("player_queues/"+(mode.equals("relative")?"skip":"seek"),obj("queue_id",required(before,"queue_id"),mode.equals("relative")?"seconds":"position",seconds));
            JSONObject after=status();return obj("accepted",true,"confirmed",Math.abs(after.optDouble("elapsed_time",-100)-expected)<3);
        }
        if(action.equals("repeat")){
            String mode=choice("mode","","off","one","all");api("player_queues/repeat",obj("queue_id",queue(),"repeat_mode",mode));return obj("accepted",true);
        }
        if(action.equals("shuffle")){
            boolean toggle=Boolean.TRUE.equals(args.opt("toggle"));
            if(toggle && args.has("enabled"))throw new Failure("ambiguous_shuffle");
            boolean enabled=!toggle && bool("enabled");
            JSONObject before=status();
            String id=required(before,"queue_id");
            Object prior=before.opt("shuffle_enabled");
            if(toggle){
                if(!(prior instanceof Boolean))throw new Failure("shuffle_state_unavailable");
                enabled=!((Boolean)prior);
            }
            if(Boolean.valueOf(enabled).equals(prior))
                return obj("accepted",true,"confirmed",true,"changed",false,"shuffle_enabled",enabled);
            api("player_queues/shuffle",obj("queue_id",id,"shuffle_enabled",enabled));
            for(int i=0;i<3 && System.nanoTime()+200000000L<DEADLINE;i++){
                JSONObject after=status();
                if(!id.equals(after.optString("queue_id")))break;
                if(Boolean.valueOf(enabled).equals(after.opt("shuffle_enabled")))
                    return obj("accepted",true,"confirmed",true,"changed",true,"shuffle_enabled",enabled);
                if(i<2)Thread.sleep(150);
            }
            return obj("ok",false,"accepted",true,"confirmed",false,"code","outcome_unconfirmed",
                "error","MA не подтвердил режим перемешивания. Повторно команду не отправляю.","retry_mutation",false);
        }
        if(action.equals("queue_items")){
            int offset=integer("offset",0,0,100000),limit=integer("limit",10,1,20);
            JSONObject q=status();String id=required(q,"queue_id");
            JSONArray all=list(api("player_queues/items",obj("queue_id",id,"offset",offset,"limit",limit))),out=new JSONArray();
            for(int i=0;i<Math.min(limit,all.length());i++){
                JSONObject item=all.getJSONObject(i),o=obj("position",offset+i+1,"queue_item_id",required(item,"queue_item_id"));
                copy(o,item,"name","duration","available");JSONObject m=item.optJSONObject("media_item");if(m!=null)o.put("media_item",media(m));out.put(o);
            }
            return obj("queue_id",id,"current_index",q.opt("current_index"),"items",out,"offset",offset,"limit",limit);
        }
        if(action.equals("queue_edit")){
            String op=choice("operation","","delete","next","move","play");String id=required(args,"queue_item_id");
            if(op.equals("move"))required(args,"shift");
            JSONObject a=obj("queue_id",queue());String command;
            if(op.equals("delete")){command="delete_item";a.put("item_id_or_index",id);}
            else if(op.equals("play")){command="play_index";a.put("index",id);}
            else{command="move_item";a.put("queue_item_id",id);a.put("pos_shift",op.equals("next")?0:integer("shift",0,-10000,10000));}
            api("player_queues/"+command,a);return obj("accepted",true);
        }
        if(action.equals("playlists")){
            JSONObject a=obj("limit",10,"offset",integer("offset",0,0,100000));
            if(args.has("query"))a.put("search",args.optString("query"));
            return obj("results",compactList(list(api("music/playlists/library_items",a)),10));
        }
        if(action.equals("playlist_tracks")){
            String id=libraryId();int offset=integer("offset",0,0,100000);
            JSONArray all=list(api("music/playlists/playlist_tracks",obj("item_id",id,"provider_instance_id_or_domain","library"))),out=new JSONArray();
            for(int i=offset;i<Math.min(all.length(),offset+10);i++){
                JSONObject item=all.getJSONObject(i),o=media(item);copy(o,item,"position");out.put(o);
            }return obj("playlist_id",id,"items",out,"total",all.length(),"offset",offset);
        }
        if(action.equals("playlist_create")){
            String name=required(args,"name");if(name.length()>200)throw new Failure("invalid_name");
            Object raw=api("music/playlists/create_playlist",obj("name",name,"provider_instance_or_domain","builtin"));
            if(!(raw instanceof JSONObject))throw new Failure("unexpected_playlist_response");return obj("created",media((JSONObject)raw));
        }
        if(action.equals("playlist_add")){
            String id=libraryId(),uri=args.optString("uri","");
            if(uri.isEmpty()){
                JSONObject cur=status().optJSONObject("current_item"),m=cur==null?null:cur.optJSONObject("media_item");
                if(m==null)throw new Failure("no_current_track");uri=required(m,"uri");
            }else uri=required(args,"uri");
            return task(api("music/playlists/add_playlist_tracks",obj("db_playlist_id",id,"uris",new JSONArray().put(uri))));
        }
        if(action.equals("playlist_remove")){
            String id=libraryId();required(args,"position");int pos=integer("position",0,0,100000);
            String expected=required(args,"expected_uri");
            JSONArray tracks=list(api("music/playlists/playlist_tracks",obj("item_id",id,"provider_instance_id_or_domain","library")));
            boolean matches=false;
            for(int i=0;i<tracks.length();i++){JSONObject t=tracks.getJSONObject(i);if(t.optInt("position",-1)==pos&&expected.equals(t.optString("uri")))matches=true;}
            if(!matches)throw new Failure("playlist_changed_refresh_tracks");
            return task(api("music/playlists/remove_playlist_tracks",obj("db_playlist_id",id,"positions_to_remove",new JSONArray().put(pos))));
        }
        if(action.equals("save_queue")){
            String name=required(args,"name");if(name.length()>200)throw new Failure("invalid_name");
            return task(api("player_queues/save_as_playlist",obj("queue_id",queue(),"name",name)));
        }
        if(action.equals("task_status"))return task(api("tasks/get",obj("task_id",required(args,"task_id"))));
        if(action.equals("history")){
            JSONObject a=obj("limit",integer("limit",10,1,20));
            if(args.has("media_type"))a.put("media_types",new JSONArray().put(choice("media_type","","track","playlist","album","radio","podcast_episode","audiobook")));
            return obj("results",compactList(list(api("music/recently_played_items",a)),20));
        }
        throw new Failure("unknown_action");
    }
    static boolean transportConfirmed(String action,JSONObject before,JSONObject after) {
        String state=after.optString("state");
        if(action.equals("pause")||action.equals("stop"))return state.equals("paused")||state.equals("idle");
        if(action.equals("resume"))return state.equals("playing");
        JSONObject a=before.optJSONObject("current_item"), b=after.optJSONObject("current_item");
        if(!state.equals("playing")||a==null||b==null)return false;
        String previous=a.optString("queue_item_id"), current=b.optString("queue_item_id");
        return !previous.isEmpty()&&!current.isEmpty()&&!previous.equals(current);
    }
    static JSONObject run(String action)throws Exception {
        if(action.equals("service_status")){
            for(String key:new String[]{"api_url","token","player_id"})
                if(settings.optString(key,"").trim().isEmpty())return obj("available",false,"configured",false,"state","idle");
            JSONObject q=status(),cur=q.optJSONObject("current_item"),m=cur==null?null:cur.optJSONObject("media_item");
            String state=q.optString("state","idle");if(!state.equals("playing")&&!state.equals("paused"))state="idle";
            return obj("state",state,"available",q.optBoolean("available",false),"playerId",required(settings,"player_id"),
                "itemId",cur==null?"":cur.optString("queue_item_id"),"title",cur==null?"":cur.optString("name"),
                "positionMs",(long)(q.optDouble("elapsed_time",0)*1000));
        }
        if(action.equals("play_uri")&&args.optBoolean("collection",false)){
            boolean shuffle=bool("shuffle");
            JSONArray providers=list(api("providers",new JSONObject())),reachable=new JSONArray();
            for(int i=0;i<providers.length();i++){
                JSONObject p=providers.getJSONObject(i);
                if(p.optBoolean("available",false))reachable.put(required(p,"instance_id"));
            }
            java.util.LinkedHashSet<String> uris=new java.util.LinkedHashSet<>();
            java.util.Set<String> expected=new java.util.HashSet<>();
            boolean complete=false;
            for(int offset=0;offset<10000;offset+=200){
                JSONArray rows=list(api("music/tracks/library_items",obj("limit",200,"offset",offset,
                    "summary",true,"order_by","sort_name","reachable_via",reachable)));
                for(int i=0;i<rows.length();i++){
                    JSONObject t=rows.getJSONObject(i);
                    if(t.optBoolean("is_playable",true)){
                        uris.add(required(t,"uri"));addTrackIdentities(expected,t);
                    }
                }
                if(rows.length()<200){complete=true;break;}
            }
            if(!complete)throw new Failure("collection_too_large");
            if(uris.isEmpty())throw new Failure("collection_empty");
            JSONObject result=startPlayback(new JSONArray(uris),shuffle,expected);
            result.put("collection_size",uris.size());result.put("shuffle",shuffle);return result;
        }
        if(action.equals("play_query")){
            String query=required(args,"query");
            JSONObject found=(JSONObject)api("music/search",obj("search_query",query,"media_types",new JSONArray().put("track"),"limit",3));
            JSONArray tracks=found.optJSONArray("tracks");
            if(tracks==null||tracks.length()==0)throw new Failure("not_found");
            if(tracks.length()!=1)return obj("ok",false,"error","ambiguous_query","choices",compactList(tracks,3));
            return startPlayback(required(tracks.getJSONObject(0),"uri"));
        }
        if(action.equals("status")){
            JSONObject q=status(),item=q.optJSONObject("current_item"),m=item==null?null:item.optJSONObject("media_item");
            if(m!=null){
                // Queue metadata is a snapshot and can retain favorite=false after a successful like.
                try {
                    JSONObject fresh=(JSONObject)api("music/item_by_uri",obj("uri",required(m,"uri")));
                    m.put("favorite",favorite(fresh));m.put("favorite_known",true);
                } catch(Exception e){m.remove("favorite");m.put("favorite_known",false);}
            }
            return q;
        }
        if(action.equals("players")){
            Object raw=api("players/all",new JSONObject());
            if(!(raw instanceof JSONArray))throw new Failure("unexpected_players_response");
            JSONArray all=(JSONArray)raw,out=new JSONArray();
            for(int i=0;i<Math.min(20,all.length());i++){
                JSONObject p=all.getJSONObject(i),o=new JSONObject();copy(o,p,"name","available","state");
                o.put("player_id",required(p,"player_id"));out.put(o);
            }return obj("players",out,"total",all.length(),"limited",all.length()>20);
        }
        if(action.equals("search")){
            String type=args.optString("media_type","track");
            if(!java.util.Arrays.asList("track","artist","album","playlist","radio").contains(type))throw new Failure("invalid_media_type");
            Object raw=api("music/search",obj("search_query",required(args,"query"),"media_types",new JSONArray().put(type),"limit",3));
            if(!(raw instanceof JSONObject))throw new Failure("unexpected_search_response");
            return obj("results",compactList(((JSONObject)raw).optJSONArray(type.equals("radio")?"radio":type+"s"),3));
        }
        if(action.equals("find_favorite")){
            Object raw=api("music/tracks/library_items",obj("favorite",true,"search",required(args,"query"),"limit",3,"offset",0));
            JSONArray list=raw instanceof JSONArray?(JSONArray)raw:raw instanceof JSONObject?((JSONObject)raw).optJSONArray("items"):null;
            if(list==null)throw new Failure("unexpected_library_response");
            return obj("results",compactList(list,3));
        }
        if(action.equals("play_default")||action.equals("play_liked")||action.equals("play_uri")||action.equals("enqueue")){
            String uri=action.equals("play_default")?required(settings,"default_uri"):action.equals("play_liked")?required(settings,"liked_uri"):required(args,"uri");
            if(!action.equals("enqueue"))return startPlayback(uri);
            api("player_queues/play_media",obj("queue_id",queue(),"media",uri,"option",choice("placement","add","add","next")));
            return obj("accepted",true,"verify_with","plugin_ma_status");
        }
        if(java.util.Arrays.asList("resume","pause","stop","next","previous").contains(action)){
            JSONObject before=status();
            if(!before.optBoolean("active",false))throw new Failure("no_active_queue");
            if(!before.optBoolean("available",true))throw new Failure("player_unavailable");
            api("player_queues/"+action,obj("queue_id",required(before,"queue_id")));
            // Verify in this already-running process: no extra ART startup per command.
            // The dispatcher may still poll when playback takes longer to settle.
            long until=System.nanoTime()+1500000000L;
            do {
                JSONObject after=status();
                if(transportConfirmed(action,before,after))return obj("accepted",true,"confirmed",true);
                Thread.sleep(100);
            } while(System.nanoTime()<until);
            return obj("accepted",true,"confirmed",false,"verify_with","plugin_ma_status");
        }
        if(action.equals("dislike"))return dislike();
        if(java.util.Arrays.asList("like","unlike","undislike","clear_rating").contains(action))return rate(action);
        return extension(action);
    }
    static String handle(String action, String settingsJson, String argsJson, long expires) {
        DEADLINE = Math.min(expires, System.nanoTime() + 20000000000L);
        JSONObject result; int code=0;
        try {
            remaining();
            settings=new JSONObject(settingsJson);
            args=new JSONObject(argsJson);
            result=run(action);if(!result.has("ok"))result.put("ok",true);if(!result.optBoolean("ok"))code=1;
        } catch(Exception e) {
            code=1;result=new JSONObject();
            try{result.put("ok",false);result.put("error",e instanceof Failure?((Failure)e).code:e instanceof SocketTimeoutException?"timeout_outcome_unknown":e instanceof javax.net.ssl.SSLException?"tls_error":e instanceof IOException?"network_outcome_unknown":"invalid_response_or_arguments");
                result.put("retry_mutation",false);}catch(Exception ignored){}
        }
        String output=result.toString();
        if(output.getBytes(StandardCharsets.UTF_8).length>MAX_OUTPUT){
            output="{\"ok\":false,\"error\":\"compact_output_too_large\",\"retry_mutation\":false}";code=1;
        }
        settings=null; args=null;
        return output;
    }

    static volatile long lastRequest = System.nanoTime();
    static volatile boolean busy;
    static void worker(String name) throws Exception {
        final android.net.LocalServerSocket server = new android.net.LocalServerSocket(name);
        Thread expiry = new Thread(() -> {
            try {
                while(true) {
                    Thread.sleep(30000);
                    if(!busy && System.nanoTime()-lastRequest>300000000000L) {
                        server.close(); System.exit(0);
                    }
                }
            } catch(Exception ignored) {}
        }, "ma-worker-idle");
        expiry.setDaemon(true); expiry.start();
        while(true) {
            try(android.net.LocalSocket client=server.accept()) {
                busy=true;lastRequest=System.nanoTime();
                if(client.getPeerCredentials().getUid()!=android.os.Process.myUid())continue;
                client.setSoTimeout(24000);
                DataInputStream in=new DataInputStream(client.getInputStream());
                int size=in.readInt();if(size<1||size>1024*1024)continue;
                byte[] request=new byte[size];in.readFully(request);
                JSONObject message=new JSONObject(new String(request,StandardCharsets.UTF_8));
                String result=handle(message.getString("action"),message.getJSONObject("settings").toString(),message.getJSONObject("args").toString(),message.getLong("expires"));
                byte[] response=result.getBytes(StandardCharsets.UTF_8);
                DataOutputStream out=new DataOutputStream(client.getOutputStream());
                boolean ok=new JSONObject(result).optBoolean("ok",false);
                out.writeInt(response.length | (ok?0:0x80000000));out.write(response);out.flush();
            } catch(Exception ignored) {
                // Never replay an interrupted request: the mutation may have succeeded.
            } finally {settings=null;args=null;lastRequest=System.nanoTime();busy=false;}
        }
    }
    public static void main(String[] argv) throws Exception {
        if(argv.length==2 && argv[0].equals("--worker")){worker(argv[1]);return;}
        String result=handle(argv.length==1?argv[0]:"",System.getenv("OPENSTATION_SETTINGS_JSON"),System.getenv("OPENSTATION_ARGS_JSON"),System.nanoTime()+20000000000L);
        System.out.println(result);
        System.exit(new JSONObject(result).optBoolean("ok",false)?0:1);
    }
}
