/* On-device supervisor. No ADB, Python, network service, or host heartbeat. */
#define _GNU_SOURCE
#include "frida-core.h"
#include "calibration.h"
#include "assets.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <ctype.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define BASE "/dev/quest3-ir-session/headset"
#define FRAMES "/dev/quest3-ir-session/headset-frames"
#define BUILD "51154110174900520"
#define MAP_BYTES (640*512*8)
/* IR source size published by irfeed: 640x512, or 1280x1024 when the front
   cameras run at full resolution (tools/gammashim writes full-size copies). */
static int ir_w=640, ir_h=512;
/* Direct frames: with the full-resolution setup live, the compositor hook maps
   the sensor service's full-size copies itself (tools/gammashim writes them and
   a completion index), so no irfeed readers or frame files are needed. */
#define FULL_DIR "/dev/quest3-ir-session/full/"
static int direct_mode;
static const unsigned char *direct_index;
static int direct_slot[26];
static unsigned long long direct_inode[26];
/* Exposure-to-stamp latency used to look up each IR frame's head pose. 1280x1024
   frames take longer to read out and process: a head-shake recording on v79
   (image motion against head rotation, 1800 frame pairs) put it at 20.7/21.6 ms
   for the left/right camera, measured from the grid-snapped completion time.
   The 640x512 value is the one tuned by eye earlier. -1 = by source size. */
static int pose_age_ms=-1;
static const char *frame_select="closest";
/* Camera-space pre-pass: brightness match between frames, denoise level. */
static const char *brightness_match="on",*denoise="off";
/* Colour look: grey, night, amber, blue, sepia, heat, or a custom colour as
   rrggbb (it becomes mid-grey; black stays black). */
static const char *look="grey";
/* 1280x1024: a colour look drawn at twice the size (finer colour, more GPU work). */
static const char *fine_looks="on";
static int valid_look(const char *v) {
    static const char *names[]={"grey","night","amber","blue","sepia","heat"};
    for(int i=0;i<6;i++) if(!strcmp(v,names[i]))return 1;
    if(strlen(v)!=6)return 0;
    for(int i=0;i<6;i++) if(!isxdigit((unsigned char)v[i]))return 0;
    return 1;
}
static volatile sig_atomic_t interrupted;
static volatile sig_atomic_t stop_sender, stop_signal;
static _Atomic int failed, cleaning, reply_done;
static int sequence, pending_id, reply_ok;
static GMutex rpc_lock;
static JsonNode *reply;
/* Set while applying a live setting: a refused call is reported, not fatal. */
static int rpc_soft;
static FridaScript *hook, *mode;
static gint64 last_heartbeat;
static const char *status = "starting";
/* What this controller runs: IR in place of the colour view, or the full-size colour decoder. */
static const char *run_mode = "ir";

static void fail(const char *message) { g_printerr("ERROR: %s\n", message); failed=1; }
static void on_signal(int sig,siginfo_t *info,void *context) {
    (void)context;stop_signal=sig;stop_sender=info?info->si_pid:0;interrupted=1;
}
static char *json_text(JsonNode *node) {
    JsonGenerator *gen=json_generator_new(); json_generator_set_root(gen,node);
    char *text=json_generator_to_data(gen,NULL); g_object_unref(gen); return text;
}
static char *quote(const char *text) {
    JsonNode *node=json_node_new(JSON_NODE_VALUE); json_node_set_string(node,text);
    char *out=json_text(node); json_node_free(node); return out;
}
static void save_status(JsonNode *stats) {
    JsonObject *obj=json_object_new();
    json_object_set_string_member(obj,"status",status);
    json_object_set_string_member(obj,"mode",run_mode);
    json_object_set_int_member(obj,"pid",getpid());
    json_object_set_string_member(obj,"controller","headset-native");
    json_object_set_boolean_member(obj,"laptopRequired",FALSE);
    if (stats) json_object_set_member(obj,"rendering",json_node_copy(stats));
    JsonNode *node=json_node_new(JSON_NODE_OBJECT); json_node_take_object(node,obj);
    char *text=json_text(node);
    /* Avoid GLib's atomic-write helpers: they can attempt writes beside /dev. */
    int fd=open(BASE "/status.new",O_WRONLY|O_CREAT|O_TRUNC|O_CLOEXEC,0600);
    if (fd>=0) { write(fd,text,strlen(text)); close(fd); rename(BASE "/status.new",BASE "/status.json"); }
    g_free(text); json_node_free(node);
}
static char *command(const char *text) {
    char *out=NULL, *err=NULL; int code=0; GError *error=NULL;
    char *argv[]={"/system/bin/sh","-c",(char*)text,NULL};
    if (!g_spawn_sync(NULL,argv,NULL,G_SPAWN_DEFAULT,NULL,NULL,&out,&err,&code,&error) || code) {
        fail(error?error->message:(err&&*err?err:"Device command failed"));
    }
    g_clear_error(&error); g_free(err); return out?g_strstrip(out):g_strdup("");
}
static void post_heartbeat(FridaScript *script) {
    if (script) frida_script_post(script,"[\"frida:rpc\",0,\"call\",\"heartbeat\",[]]",NULL);
}
static void pump(void) {
    for (int i=0; i<64 && g_main_context_iteration(NULL,FALSE); i++) {}
    gint64 now=g_get_monotonic_time();
    if (!cleaning && now-last_heartbeat>=500000) {
        post_heartbeat(hook); post_heartbeat(mode); last_heartbeat=now;
    }
}
#define CONTROL BASE "/control.req"
static int controls_pending(void) {struct stat st;return stat(CONTROL,&st)==0 && st.st_size>0;}
static void pause_ms(int ms) {
    gint64 end=g_get_monotonic_time()+(gint64)ms*1000;
    while (g_get_monotonic_time()<end && !interrupted && !failed && !controls_pending()) {pump(); g_usleep(2000);}
}
static void on_message(FridaScript *script,const char *message,GBytes *data,gpointer unused) {
    (void)script; (void)data; (void)unused;
    JsonParser *p=json_parser_new();
    if (!json_parser_load_from_data(p,message,-1,NULL)) {g_object_unref(p); fail("Invalid agent message"); return;}
    JsonObject *obj=json_node_get_object(json_parser_get_root(p));
    const char *type=json_object_get_string_member(obj,"type");
    JsonNode *payload=json_object_get_member(obj,"payload");
    if (!strcmp(type,"send") && payload && JSON_NODE_HOLDS_ARRAY(payload)) {
        JsonArray *a=json_node_get_array(payload);
        if (json_array_get_length(a)>=4 && !strcmp(json_array_get_string_element(a,0),"frida:rpc")) {
            /* Frida emits on its own thread while rpc() waits on the main
               thread. json-glib reference counts are not atomic and
               json_node_copy() shares the objects underneath, so a shallow copy
               used on the main thread while this parser is released here
               corrupted the heap (free() of 0x2 in g_hash_table_remove_all_nodes,
               after minutes of status calls). Hand over an independent deep
               copy, and only after the parser is gone. */
            int id=(int)json_array_get_int_element(a,1);
            int ok=!strcmp(json_array_get_string_element(a,2),"ok");
            char *text=json_text(json_array_get_element(a,3));
            g_object_unref(p);
            JsonNode *result=text?json_from_string(text,NULL):NULL;
            g_free(text);
            g_mutex_lock(&rpc_lock);
            if (pending_id && id==pending_id && !reply_done) {
                reply_ok=ok; reply=result; result=NULL;
                /* Publish completion last, with release ordering. */
                reply_done=1;
            }
            g_mutex_unlock(&rpc_lock);
            if (result) json_node_free(result);
            return;
        }
    }
    g_print("AGENT %s\n",message);
    if (!strcmp(type,"error")) fail("Injected script error");
    if (payload && JSON_NODE_HOLDS_OBJECT(payload)) {
        JsonObject *event=json_node_get_object(payload);
        if (json_object_has_member(event,"kind") && !strcmp(json_object_get_string_member(event,"kind"),"error")) fail("IR agent stopped");
    }
    g_object_unref(p);
}
static void on_detached(FridaSession *s,FridaSessionDetachReason reason,FridaCrash *crash,gpointer unused) {
    (void)s; (void)crash; (void)unused;
    if (!cleaning) {g_printerr("Session detached: %d\n",reason); fail("Target exited or the local Frida session was lost");}
}
static JsonNode *rpc(FridaScript *script,const char *name,const char *args,GBytes *binary) {
    if (!script) return NULL;
    g_mutex_lock(&rpc_lock);
    pending_id=++sequence; reply_done=reply_ok=0; reply=NULL;
    int id=pending_id;
    g_mutex_unlock(&rpc_lock);
    char *method=quote(name);
    char *message=g_strdup_printf("[\"frida:rpc\",%d,\"call\",%s,%s]",id,method,args);
    frida_script_post(script,message,binary); g_free(message); g_free(method);
    gint64 deadline=g_get_monotonic_time()+10000000;
    while (!reply_done && g_get_monotonic_time()<deadline && (!interrupted||cleaning) && (!failed||cleaning)) {pump(); g_usleep(1000);}
    g_mutex_lock(&rpc_lock);
    pending_id=0;JsonNode *result=reply;reply=NULL;int done=reply_done,ok=reply_ok;
    g_mutex_unlock(&rpc_lock);
    if (!done || !ok || !result) {
        char *detail=result?json_text(result):g_strdup("timed out, stopped, or no result");
        g_printerr("RPC %s: %s\n",name,detail); g_free(detail); if(!rpc_soft) failed=1;
        if (result) json_node_free(result);result=NULL;
    }
    return result;
}
static int call(FridaScript *script,const char *name,const char *args) {
    JsonNode *r=rpc(script,name,args,NULL); if (!r) return 0; json_node_free(r); return 1;
}
static FridaScript *load_script(FridaDevice *device,int pid,const char *source,FridaSession **session) {
    GError *error=NULL;
    *session=frida_device_attach_sync(device,pid,NULL,NULL,&error);
    if (!*session) goto error;
    g_signal_connect(*session,"detached",G_CALLBACK(on_detached),NULL);
    FridaScriptOptions *options=frida_script_options_new();
    frida_script_options_set_runtime(options,FRIDA_SCRIPT_RUNTIME_QJS);
    frida_script_options_set_name(options,"quest3-ir-headset");
    FridaScript *script=frida_session_create_script_sync(*session,source,options,NULL,&error);
    g_object_unref(options);
    if (!script) goto error;
    g_signal_connect(script,"message",G_CALLBACK(on_message),NULL);
    frida_script_load_sync(script,NULL,&error);
    if (error) {g_object_unref(script); goto error;}
    return script;
error:
    fail(error?error->message:"Could not load local Frida script"); g_clear_error(&error); return NULL;
}
/* IPD overlay repair (tools/ipd_repair.js): after a compositor restart the overlay's lens
   sensor channel can stop receiving events; give it a fresh one. Never fatal. */
static void repair_ipd(FridaDevice *device,int compositor) {
    GError *error=NULL;FridaSession *s=frida_device_attach_sync(device,compositor,NULL,NULL,&error);
    if(!s){g_printerr("IPD overlay check skipped: %s\n",error?error->message:"attach failed");g_clear_error(&error);return;}
    FridaScriptOptions *options=frida_script_options_new();
    frida_script_options_set_runtime(options,FRIDA_SCRIPT_RUNTIME_QJS);
    frida_script_options_set_name(options,"quest3-ir-ipd");
    FridaScript *script=frida_session_create_script_sync(s,asset_ipd,options,NULL,&error);g_object_unref(options);
    if(script){g_signal_connect(script,"message",G_CALLBACK(on_message),NULL);frida_script_load_sync(script,NULL,&error);}
    if(script && !error){
        int soft=rpc_soft;rpc_soft=1;JsonNode *r=rpc(script,"repair","[]",NULL);rpc_soft=soft;
        if(r){char *t=json_text(r);g_print("IPD overlay: %s\n",t);g_free(t);json_node_free(r);}
    } else g_printerr("IPD overlay check skipped: %s\n",error?error->message:"script failed");
    g_clear_error(&error);
    int was=cleaning;cleaning=1;
    if(script){frida_script_unload_sync(script,NULL,NULL);g_object_unref(script);}
    frida_session_detach_sync(s,NULL,NULL);g_object_unref(s);cleaning=was;
}
/* --test-cmodule PID: the compositor C module in a throwaway process. */
static int test_cmodule(int pid) {
    FridaDeviceManager *m=frida_device_manager_new();GError *error=NULL;
    FridaDevice *d=frida_device_manager_get_device_by_type_sync(m,FRIDA_DEVICE_TYPE_LOCAL,0,NULL,&error);
    FridaSession *s=d?frida_device_attach_sync(d,pid,NULL,NULL,&error):NULL;
    int ok=0;
    if(s) {
        char *c=quote(asset_c);
        char *source=g_strdup_printf("const C_SOURCE=%s;\nconst IMPORT_NAMES=%s;\n%s",c,asset_cmodule_imports,asset_cmtest);g_free(c);
        FridaScriptOptions *options=frida_script_options_new();frida_script_options_set_runtime(options,FRIDA_SCRIPT_RUNTIME_QJS);
        FridaScript *script=frida_session_create_script_sync(s,source,options,NULL,&error);g_object_unref(options);g_free(source);
        if(script){g_signal_connect(script,"message",G_CALLBACK(on_message),NULL);frida_script_load_sync(script,NULL,&error);}
        if(script && !error){
            JsonNode *r=rpc(script,"test","[]",NULL);
            if(r){char *t=json_text(r);g_print("cmodule test: %s\n",t);g_free(t);json_node_free(r);ok=1;}
        }
        if(script){frida_script_unload_sync(script,NULL,NULL);g_object_unref(script);}
        frida_session_detach_sync(s,NULL,NULL);g_object_unref(s);
    }
    if(error){g_printerr("cmodule test failed: %s\n",error->message);g_clear_error(&error);}
    if(d)g_object_unref(d);frida_device_manager_close_sync(m,NULL,NULL);g_object_unref(m);
    return ok&&!failed?0:1;
}
static int process(const char *name) {
    char *cmd=g_strdup_printf("pidof %s",name), *text=command(cmd); g_free(cmd);
    char *end; long pid=strtol(text,&end,10);
    if (pid<=1 || (*end && *end!='\n')) {fail("Expected one matching system process"); pid=0;}
    g_free(text); return (int)pid;
}
typedef struct {unsigned long long inode; int fd;} Buffer;
static int compare_buffer(const void *a,const void *b) {
    const Buffer *x=a,*y=b; return (x->inode>y->inode)-(x->inode<y->inode);
}
static int buffers(int pid,Buffer out[26]) {
    char path[160]; snprintf(path,sizeof(path),"/proc/%d/fd",pid);
    DIR *dir=opendir(path); if (!dir) {fail("Cannot inspect sensor buffer descriptors"); return 0;}
    int count=0; struct dirent *entry;
    while ((entry=readdir(dir))) {
        char *end; long fd=strtol(entry->d_name,&end,10); if (*end || fd<0 || fd>1000000) continue;
        snprintf(path,sizeof(path),"/proc/%d/fd/%ld",pid,fd);
        char target[256]; ssize_t n=readlink(path,target,sizeof(target)-1);
        if (n<0) continue; target[n]=0;
        if (!strstr(target,"dmabuf")) continue;
        struct stat st; if (stat(path,&st) || st.st_size!=327680) continue;
        if (count<26) out[count]=(Buffer){st.st_ino,(int)fd}; count++;
    }
    closedir(dir);
    if (count!=26) {fail("Expected 26 distinct 640x512 sensor buffers"); return 0;}
    qsort(out,26,sizeof(Buffer),compare_buffer);
    for (int i=1;i<26;i++) if (out[i].inode==out[i-1].inode || (i!=13 && out[i].inode-out[i-1].inode!=2)) {
        fail("Sensor allocation changed; refusing guessed eye mapping"); return 0;
    }
    return 1;
}
static int start_reader(int sensors,const char *eye,Buffer *fds) {
    pid_t parent=getpid(), pid=fork();
    if (pid!=0) {if(pid<0) fail("Reader fork failed"); return pid;}
    prctl(PR_SET_PDEATHSIG,SIGTERM); if (getppid()!=parent) _exit(1);
    char path[180], sensor[32], fdargs[13][16]; char *argv[17];
    snprintf(path,sizeof(path),BASE "/%s.log",eye);
    int log=open(path,O_WRONLY|O_CREAT|O_TRUNC,0600); if(log<0) _exit(1);
    dup2(log,1); dup2(log,2); close(log);
    int null=open("/dev/null",O_RDONLY); if(null>=0) {dup2(null,0);close(null);}
    /* The compositor has a different uid. Match the maintained reader protocol:
       only image/sequence files are readable, executables and logs stay private. */
    umask(0022);
    const char *suffix[]={".raw",".raw.tmp",".raw.rgba.seq",".raw.stamp",".raw.stamp.tmp"};
    for(int i=0;i<5;i++){snprintf(path,sizeof(path),FRAMES "/%s%s",eye,suffix[i]);chmod(path,0644);}
    snprintf(sensor,sizeof(sensor),"%d",sensors); snprintf(path,sizeof(path),FRAMES "/%s.raw",eye);
    argv[0]=BASE "/irfeed"; argv[1]=sensor; argv[2]=path;
    for(int i=0;i<13;i++){snprintf(fdargs[i],sizeof(fdargs[i]),"%d",fds[i].fd);argv[i+3]=fdargs[i];}
    argv[16]=NULL; execv(argv[0],argv); _exit(127);
}
/* The sensor service's index has an entry and a full-size copy for each of the
   26 buffers, and both eyes finish new frames. Keeps the index mapped for the
   stale check (direct_sequence). */
static int direct_ready(const Buffer pool[26]) {
    int fd=open(FULL_DIR "index.bin",O_RDONLY|O_CLOEXEC); if(fd<0) return 0;
    struct stat st; if(fstat(fd,&st)||st.st_size<4096){close(fd);return 0;}
    unsigned char *ix=mmap(NULL,4096,PROT_READ,MAP_SHARED,fd,0); close(fd);
    if(ix==MAP_FAILED) return 0;
    int ok=*(const unsigned *)ix==0x31495347u;
    unsigned long long first[26]={0};
    for(int i=0;ok&&i<26;i++) {
        direct_slot[i]=-1; direct_inode[i]=pool[i].inode;
        for(int j=0;j<64;j++) if(__atomic_load_n((const unsigned long long *)(ix+16+j*32),__ATOMIC_ACQUIRE)==pool[i].inode){direct_slot[i]=j;break;}
        char path[96]; snprintf(path,sizeof(path),FULL_DIR "%llu.raw",pool[i].inode);
        if(direct_slot[i]<0||stat(path,&st)||st.st_size<1280*1024) ok=0;
        else first[i]=__atomic_load_n((const unsigned long long *)(ix+16+direct_slot[i]*32+8),__ATOMIC_ACQUIRE);
    }
    int moved[2]={0,0};
    for(int t=0;ok&&t<30&&!(moved[0]&&moved[1]);t++) {
        pause_ms(100);
        for(int i=0;i<26;i++) if(__atomic_load_n((const unsigned long long *)(ix+16+direct_slot[i]*32+8),__ATOMIC_ACQUIRE)!=first[i]) moved[i>=13]=1;
    }
    if(!ok||!moved[0]||!moved[1]){munmap(ix,4096);return 0;}
    direct_index=ix; return 1;
}
/* Newest finished frame number of one eye (0 left, 1 right) in direct mode. */
static int direct_sequence(int eye,unsigned long long *out) {
    unsigned long long best=0;
    for(int i=eye*13;i<eye*13+13;i++) {
        unsigned long long q=__atomic_load_n((const unsigned long long *)(direct_index+16+direct_slot[i]*32+8),__ATOMIC_ACQUIRE);
        if(q>best) best=q;
    }
    *out=best; return 1;
}
static int read_sequence(const char *eye,unsigned long long *out) {
    char path[180]; snprintf(path,sizeof(path),FRAMES "/%s.raw.rgba.seq",eye);
    int fd=open(path,O_RDONLY|O_CLOEXEC); if(fd<0) return 0;
    ssize_t n=read(fd,out,8); close(fd); return n==8;
}
static int readers_advancing(void) {
    unsigned long long previous[2]={0,0}, value; int advances[2]={0,0}, seen[2]={0,0};
    gint64 deadline=g_get_monotonic_time()+30000000;
    while(!interrupted && !failed && g_get_monotonic_time()<deadline) {
        for(int eye=0;eye<2;eye++) if(read_sequence(eye?"right":"left",&value)) {
            if(seen[eye] && value!=previous[eye]) advances[eye]++;
            previous[eye]=value; seen[eye]=1;
        }
        if(advances[0]>=2 && advances[1]>=2) return 1;
        pause_ms(100);
    }
    fail("Both IR readers did not advance; RGB remains available"); return 0;
}
static int array_values(JsonObject *obj,const char *key,double *out,int count) {
    if(!json_object_has_member(obj,key)) return 0;
    JsonNode *node=json_object_get_member(obj,key); if(!JSON_NODE_HOLDS_ARRAY(node)) return 0;
    JsonArray *a=json_node_get_array(node); if(json_array_get_length(a)!=(guint)count) return 0;
    for(int i=0;i<count;i++){out[i]=json_array_get_double_element(a,i);if(!isfinite(out[i]))return 0;}
    return 1;
}
static JsonArray *numbers(const double *values,int count) {
    JsonArray *a=json_array_new(); for(int i=0;i<count;i++) json_array_add_double_element(a,values[i]); return a;
}
static int calibration(IrCamera camera[4]) {
    JsonParser *p=json_parser_new(); GError *error=NULL;
    if(!json_parser_load_from_file(p,"/persist/calibration/camera_calibration.json",&error)) {
        fail(error?error->message:"Cannot read factory calibration");g_clear_error(&error);g_object_unref(p);return 0;
    }
    JsonObject *root=json_node_get_object(json_parser_get_root(p));
    JsonArray *a=json_object_get_array_member(root,"CameraCalibration"); int found=0;
    if(a) for(guint i=0;i<json_array_get_length(a);i++) {
        JsonObject *c=json_array_get_object_element(a,i); JsonNode *id=json_object_get_member(c,"Id");
        int number=json_node_get_value_type(id)==G_TYPE_STRING?atoi(json_node_get_string(id)):(int)json_node_get_int(id);
        int index=number==0?0:number==1?1:number==4?2:number==5?3:-1;
        if(index<0)continue;
        JsonObject *projection=json_object_get_object_member(c,"Projection"), *distortion=json_object_get_object_member(c,"Distortion");
        double size[2];
        if(!projection || !distortion || strcmp(json_object_get_string_member(projection,"Model"),"PinholeSymmetric") ||
           strcmp(json_object_get_string_member(distortion,"Model"),"Fisheye62") ||
           !array_values(projection,"Coefficients",camera[index].projection,3) ||
           !array_values(distortion,"Coefficients",camera[index].distortion,8) ||
           !array_values(c,"DeviceFromCamera",camera[index].pose,16) || !array_values(c,"ImageSize",size,2) ||
           size[0]!=(index<2?1280:2328) || size[1]!=(index<2?1024:1748) || (found&(1<<index))) {
            fail("Unsupported or invalid factory calibration");g_object_unref(p);return 0;
        }
        found|=1<<index;
    }
    g_object_unref(p);if(found!=15){fail("Missing factory camera pair");return 0;}return 1;
}
static char *hook_source(IrCamera camera[4],double brightness,const char *filter,double sharpness,const char *aa) {
    JsonObject *obj=json_object_new();
    json_object_set_string_member(obj,"directory",FRAMES);
    json_object_set_int_member(obj,"rotate",90);json_object_set_boolean_member(obj,"mirror",FALSE);
    json_object_set_boolean_member(obj,"swapEyes",FALSE);json_object_set_boolean_member(obj,"normalize",TRUE);
    json_object_set_double_member(obj,"zoom",1);json_object_set_boolean_member(obj,"stretch",FALSE);
    json_object_set_boolean_member(obj,"calibration",TRUE);json_object_set_boolean_member(obj,"poseCorrection",TRUE);
    json_object_set_string_member(obj,"poseMethod","image");json_object_set_int_member(obj,"poseAgeMs",pose_age_ms>=0?pose_age_ms:(ir_w==1280?21:8));
    json_object_set_int_member(obj,"irDelayMs",0);json_object_set_string_member(obj,"frameSelect",frame_select);json_object_set_boolean_member(obj,"brightnessMatch",!strcmp(brightness_match,"on"));json_object_set_string_member(obj,"denoise",denoise);json_object_set_string_member(obj,"look",look);json_object_set_string_member(obj,"filter",filter);
    json_object_set_double_member(obj,"brightness",brightness);json_object_set_double_member(obj,"sgsrSharpness",sharpness);
    json_object_set_string_member(obj,"antialiasing",aa);
    double size[]={1280,960};json_object_set_array_member(obj,"outputSize",numbers(size,2));
    /* The output keeps colour at half size: twice as large, a look has a colour per camera pixel. */
    double fine[]={2560,1920};if(ir_w==1280)json_object_set_array_member(obj,"lookSize",numbers(fine,2));
    json_object_set_boolean_member(obj,"fineLooks",!strcmp(fine_looks,"on"));
    double irsource[]={ir_w,ir_h};json_object_set_array_member(obj,"irSize",numbers(irsource,2));
    if(direct_mode) {
        JsonObject *df=json_object_new();JsonArray *eyes[2]={json_array_new(),json_array_new()};
        for(int i=0;i<26;i++) json_array_add_int_element(eyes[i>=13],(gint64)direct_inode[i]);
        json_object_set_string_member(df,"dir",FULL_DIR);
        json_object_set_array_member(df,"left",eyes[0]);json_object_set_array_member(df,"right",eyes[1]);
        json_object_set_object_member(obj,"directFrames",df);
    }
    JsonArray *poses=json_array_new(), *warps=json_array_new();
    for(int eye=0;eye<2;eye++) {
        double pose[7],rotation[9];ir_camera_pose(&camera[2+eye],pose);ir_rotation(&camera[eye],&camera[2+eye],rotation);
        json_array_add_array_element(poses,numbers(pose,7));
        JsonObject *warp=json_object_new();json_object_set_array_member(warp,"rotation",numbers(rotation,9));
        json_object_set_array_member(warp,"projection",numbers(camera[eye].projection,3));
        json_object_set_array_member(warp,"distortion",numbers(camera[eye].distortion,8));
        double irsize[]={1280,1024};json_object_set_array_member(warp,"size",numbers(irsize,2));
        json_array_add_object_element(warps,warp);
    }
    json_object_set_array_member(obj,"cameraPoses",poses);json_object_set_array_member(obj,"warpParameters",warps);
    JsonNode *node=json_node_new(JSON_NODE_OBJECT);json_node_take_object(node,obj);char *options=json_text(node);
    char *c=quote(asset_c),*contexts=quote(asset_contexts),*sgsr=quote(asset_sgsr),*edge=quote(asset_aa),*warp=quote(asset_warp);
    char *source=g_strdup_printf("const OPTIONS=%s;\nconst C_SOURCE=%s;\nconst CONTEXT_SOURCE=%s;\nconst SGSR_SOURCE=%s;\nconst AA_SOURCE=%s;\nconst WARP_SOURCE=%s;\n%s",options,c,contexts,sgsr,edge,warp,asset_js);
    g_free(options);g_free(c);g_free(contexts);g_free(sgsr);g_free(edge);g_free(warp);json_node_free(node);return source;
}
/* Display refresh override (debug.oculus.refreshRate). The first change starts
   a guard process that puts the previous value back when the controller exits,
   even if it is killed. hz=0 puts the previous value back now. */
static int lock_fd=-1, guard_write=-1;
static pid_t guard_pid=0;
static char *old_refresh=NULL;
static int display_override(int hz) {
    if(!guard_pid) {
        g_free(old_refresh);
        old_refresh=command("runcon u:r:shell:s0 /system/bin/getprop debug.oculus.refreshRate");
        int p[2];
        if(failed || pipe2(p,O_CLOEXEC)) {fail("Cannot start display restoration guard");return 0;}
        guard_pid=fork();
        if(guard_pid<0){guard_pid=0;close(p[0]);close(p[1]);fail("Display guard fork failed");return 0;}
        if(guard_pid==0) {
            close(p[1]);if(lock_fd>=0)close(lock_fd);char b;
            while(read(p[0],&b,1)<0 && errno==EINTR){}
            /* Exact previous override, even if the controller is killed. */
            execl("/system/bin/runcon","runcon","u:r:shell:s0","/system/bin/setprop","debug.oculus.refreshRate",old_refresh,NULL);_exit(1);
        }
        close(p[0]);guard_write=p[1];
    }
    char value[16];
    if(hz) snprintf(value,sizeof(value),"%d",hz); else g_strlcpy(value,old_refresh?old_refresh:"",sizeof(value));
    for(char *c=value;*c;c++) if(*c<'0'||*c>'9') {fail("Unexpected refresh rate value");return 0;}
    char *cmd=g_strdup_printf("runcon u:r:shell:s0 /system/bin/sh -c 'setprop debug.oculus.refreshRate \"%s\"; getprop debug.oculus.refreshRate'",value);
    char *actual=command(cmd);g_free(cmd);
    int ok=!strcmp(actual,value);g_free(actual);
    if(!ok)fail("Display override was rejected");
    return ok&&!failed;
}
static void release_display_guard(void) {
    if(guard_write>=0){close(guard_write);guard_write=-1;}
    if(guard_pid>0){waitpid(guard_pid,NULL,0);guard_pid=0;}
    g_free(old_refresh);old_refresh=NULL;
}

/* Live settings: `ir-headset --set <key> <value>` leaves a line in CONTROL and
   the running controller applies it within a few ms. */
static int valid_setting(const char *key,const char *value) {
    char *end;double n=strtod(value,&end);int number=*value && !*end && isfinite(n);
    if(!strcmp(key,"brightness"))return number && n>=0 && n<=4;
    if(!strcmp(key,"filter"))return !strcmp(value,"linear")||!strcmp(value,"cubic")||!strcmp(value,"sgsr");
    if(!strcmp(key,"refresh"))return number && (n==0||n==72||n==80||n==90||n==120);
    if(!strcmp(key,"pose-age"))return number && n>=0 && n<=60 && n==(int)n;
    if(!strcmp(key,"frame-select"))return !strcmp(value,"closest")||!strcmp(value,"newest");
    if(!strcmp(key,"denoise"))return !strcmp(value,"off")||!strcmp(value,"low")||!strcmp(value,"medium")||!strcmp(value,"high");
    if(!strcmp(key,"match"))return !strcmp(value,"on")||!strcmp(value,"off");
    if(!strcmp(key,"look"))return valid_look(value);
    if(!strcmp(key,"fine-looks"))return !strcmp(value,"on")||!strcmp(value,"off");
    return 0;
}
static void apply_controls(void) {
    if(!controls_pending())return;
    /* Writers append whole lines under the same lock; take them and truncate. */
    int fd=open(CONTROL,O_RDWR|O_CLOEXEC);if(fd<0)return;
    flock(fd,LOCK_EX);
    char buffer[2048];ssize_t n=read(fd,buffer,sizeof(buffer)-1);
    if(ftruncate(fd,0)){}
    flock(fd,LOCK_UN);close(fd);
    if(n<=0)return;
    buffer[n]=0;char *text=g_strdup(buffer);
    char **lines=g_strsplit(text,"\n",0);
    for(char **line=lines;*line;line++) {
        char key[32],value[32];
        if(sscanf(*line,"%31s %31s",key,value)!=2 || !valid_setting(key,value))continue;
        char *args=NULL;const char *method=NULL;
        if(!strcmp(key,"brightness")){method="setbrightness";args=g_strdup_printf("[%s]",value);}
        else if(!strcmp(key,"filter")){method="setfilter";args=g_strdup_printf("[\"%s\"]",value);}
        else if(!strcmp(key,"pose-age")){method="setposeage";args=g_strdup_printf("[%s]",value);}
        else if(!strcmp(key,"frame-select")){method="setframeselect";args=g_strdup_printf("[\"%s\"]",value);}
        else if(!strcmp(key,"denoise")){method="setdenoise";args=g_strdup_printf("[\"%s\"]",value);}
        else if(!strcmp(key,"match")){method="setmatch";args=g_strdup_printf("[\"%s\"]",value);}
        else if(!strcmp(key,"look")){method="setlook";args=g_strdup_printf("[\"%s\"]",value);}
        else if(!strcmp(key,"fine-looks")){method="setfinelooks";args=g_strdup_printf("[\"%s\"]",value);}
        else if(!strcmp(key,"refresh")){
            if(display_override(atoi(value)))g_print("Display refresh set to %s.\n",*value=='0'?"default":value);
            continue;
        }
        rpc_soft=1;JsonNode *r=rpc(hook,method,args,NULL);rpc_soft=0;
        if(r){json_node_free(r);g_print("Live setting %s = %s applied.\n",key,value);}
        else g_printerr("Live setting %s = %s refused.\n",key,value);
        g_free(args);
    }
    g_strfreev(lines);g_free(text);
}
static int remote_set(const char *key,const char *value) {
    if(!valid_setting(key,value)){fputs("Invalid setting\n",stderr);return 2;}
    int fd=open(BASE "/controller.pid",O_RDONLY|O_CLOEXEC);
    if(fd<0 || flock(fd,LOCK_EX|LOCK_NB)==0) {
        if(fd>=0)close(fd);g_print("{\"status\":\"stopped\"}\n");return 0;
    }
    close(fd);
    char *line=g_strdup_printf("%s %s\n",key,value);
    int out=open(CONTROL,O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC,0600);
    int ok=out>=0 && flock(out,LOCK_EX)==0 && write(out,line,strlen(line))==(ssize_t)strlen(line);
    if(out>=0)close(out);
    g_free(line);
    if(!ok){fputs("Cannot queue the setting\n",stderr);return 1;}
    g_print("{\"status\":\"queued\"}\n");return 0;
}

static int remote_control(int stop) {
    int fd=open(BASE "/controller.pid",O_RDONLY|O_CLOEXEC);
    if(fd<0 || flock(fd,LOCK_EX|LOCK_NB)==0) {
        if(fd>=0)close(fd);g_print("{\"status\":\"stopped\"}\n");return 0;
    }
    char text[32]={0};read(fd,text,sizeof(text)-1);int pid=atoi(text);
    if(stop) {
        int handle=(int)syscall(SYS_pidfd_open,pid,0); char path[80],exe[256];
        snprintf(path,sizeof(path),"/proc/%d/exe",pid);ssize_t n=readlink(path,exe,sizeof(exe)-1);
        if(n>=0)exe[n]=0;
        if(handle<0 || n<0 || strcmp(exe,BASE "/ir-headset")) {if(handle>=0)close(handle);close(fd);g_printerr("Controller identity check failed\n");return 1;}
        int result=(int)syscall(SYS_pidfd_send_signal,handle,SIGTERM,NULL,0);close(handle);close(fd);
        g_print("{\"status\":\"stopping\"}\n");return result<0;
    }
    close(fd);char *output=NULL;
    if(!g_file_get_contents(BASE "/status.json",&output,NULL,NULL)) output=g_strdup("{\"status\":\"starting\"}");
    g_print("%s\n",output);g_free(output);return 0;
}

/* --colour: the colour cameras' full-size frames (ir1280.sh colour-full) carry
   their colour as a fine pattern in the luma; tools/colour_decode.js decodes it on
   the compositor's GPU in place of the purple image the ISP makes of them. Same
   lock, status file and --stop as IR, so only one of the two runs. The decoder
   only reads camera buffers; when this controller stops (or dies, or its
   heartbeat stops for 4 s) the compositor shows the camera image unchanged. */
/* --colour --raw: colour from the sensors' raw frames (ir1280.sh colour-raw); with
   --chip the camera image is in colour already and the raw frames only add fine
   detail (ir1280.sh colour-chip). The
   helper ir-rawcolour (headset/rawcolour.cpp) hands them to the decoder. This
   controller starts it, starts it again when it exits (it does when the camera
   stack hands out new buffers: status 8), and stops it with itself; it also stops
   by itself when this process dies. Without the helper the decoder falls back to
   decoding the YUV frames. */
static pid_t raw_helper=0;static gint64 raw_next_start=0;static int raw_starts=0;
static void raw_helper_start(void) {
    pid_t pid=fork();
    if(pid<0){g_printerr("Cannot start ir-rawcolour: %s\n",strerror(errno));raw_next_start=g_get_monotonic_time()+10000000;return;}
    if(pid==0) {
        int log=open(BASE "/rawcolour.log",O_WRONLY|O_CREAT|O_APPEND|O_CLOEXEC,0600);
        if(log>=0){dup2(log,1);dup2(log,2);}
        int null=open("/dev/null",O_RDONLY|O_CLOEXEC);if(null>=0)dup2(null,0);
        execl(BASE "/ir-rawcolour","ir-rawcolour",(char*)NULL);
        _exit(127);
    }
    raw_helper=pid;raw_starts++;
}
static void raw_helper_check(void) {
    if(raw_helper>0) {
        int st=0;if(waitpid(raw_helper,&st,WNOHANG)!=raw_helper)return;
        int code=WIFEXITED(st)?WEXITSTATUS(st):-WTERMSIG(st);
        g_print("ir-rawcolour exited (%d); starting it again.\n",code);
        raw_helper=0;
        raw_next_start=g_get_monotonic_time()+(code==8?0:raw_starts<5?2000000:10000000);
    }
    if(g_get_monotonic_time()>=raw_next_start)raw_helper_start();
}
static void raw_helper_stop(void) {
    if(raw_helper<=0)return;
    kill(raw_helper,SIGTERM);
    for(int i=0;i<40;i++){if(waitpid(raw_helper,NULL,WNOHANG)==raw_helper){raw_helper=0;return;}pause_ms(50);}
    kill(raw_helper,SIGKILL);waitpid(raw_helper,NULL,0);raw_helper=0;
}

/* The app's colour settings (BASE/colour.json, a JSON object such as
   {"brightness":2.5}): read at start, and again whenever the file changes. Returns
   NULL when the file is missing or not a JSON object. */
#define COLOUR_SETTINGS BASE "/colour.json"
static char *colour_settings(gint64 *stamp) {
    struct stat st;if(stat(COLOUR_SETTINGS,&st)){*stamp=0;return NULL;}
    *stamp=(gint64)st.st_mtim.tv_sec*1000000000LL+st.st_mtim.tv_nsec;
    char *text=NULL;if(!g_file_get_contents(COLOUR_SETTINGS,&text,NULL,NULL))return NULL;
    JsonParser *parser=json_parser_new();int ok=json_parser_load_from_data(parser,text,-1,NULL)&&
        json_parser_get_root(parser)&&JSON_NODE_HOLDS_OBJECT(json_parser_get_root(parser));
    g_object_unref(parser);
    if(!ok){g_printerr("Ignoring %s: not a JSON object\n",COLOUR_SETTINGS);g_free(text);return NULL;}
    return text;
}

/* The app asks for pictures by writing BASE/pictures.request ("<prefix>", a path in
 * PICTURES, optionally followed by " camera": the camera's own image, not our decoded
 * one); the decoder writes them, and the answer goes to BASE/pictures.result.
 * PICTURES belongs to the compositor's user: the decoder writes from its process. */
#define PICTURES "/dev/quest3-ir-session/pictures"
static void colour_pictures(int capture,int compositor) {
    char *text=NULL;gsize length=0;
    if(!g_file_get_contents(BASE "/pictures.request",&text,&length,NULL))return;
    unlink(BASE "/pictures.request");
    g_strstrip(text);
    {
        char proc[32];struct stat owner;snprintf(proc,sizeof proc,"/proc/%d",compositor);
        mkdir(PICTURES,0700);
        if(stat(proc,&owner)==0){if(chown(PICTURES,owner.st_uid,owner.st_gid)){}}
        chmod(PICTURES,0700);
    }
    int camera=capture;
    if(g_str_has_suffix(text," camera")){text[strlen(text)-7]=0;camera=1;}
    char *prefix=quote(text),*args=g_strdup_printf("[%s,%s]",prefix,camera?"true":"false");
    rpc_soft=1;JsonNode *r=rpc(hook,"savePictures",args,NULL);rpc_soft=0;
    char *answer=r?json_text(r):g_strdup("{\"error\":\"the decoder could not take the pictures\"}");
    g_file_set_contents(BASE "/pictures.result.new",answer,-1,NULL);
    rename(BASE "/pictures.result.new",BASE "/pictures.result");
    g_print("Pictures: %s\n",answer);
    if(r)json_node_free(r);
    g_free(answer);g_free(args);g_free(prefix);g_free(text);
}

static int colour_main(double seconds, int raw, int chip, int capture) {
    run_mode="colour";
    mkdir("/dev/quest3-ir-session",0755);mkdir(BASE,0700);chmod(BASE,0700);umask(0077);
    int lock=open(BASE "/controller.pid",O_RDWR|O_CREAT|O_CLOEXEC,0600);
    if(lock<0||flock(lock,LOCK_EX|LOCK_NB)){fputs("Another headset controller is running\n",stderr);return 1;}
    lock_fd=lock;unlink(CONTROL);
    if(ftruncate(lock,0)){}
    dprintf(lock,"%d\n",getpid());
    struct sigaction action={0};action.sa_sigaction=on_signal;action.sa_flags=SA_SIGINFO;
    sigemptyset(&action.sa_mask);sigaction(SIGINT,&action,NULL);sigaction(SIGTERM,&action,NULL);
    signal(SIGHUP,SIG_IGN);signal(SIGPIPE,SIG_IGN);
    status="starting colour decoder";save_status(NULL);
    FridaDeviceManager *manager=frida_device_manager_new();FridaDevice *device=NULL;FridaSession *session=NULL;
    GError *error=NULL;int compositor=0;
    device=frida_device_manager_get_device_by_type_sync(manager,FRIDA_DEVICE_TYPE_LOCAL,0,NULL,&error);
    if(!device){fail(error?error->message:"No local Frida device");g_clear_error(&error);goto cleanup;}
    /* ir1280.sh restarts the compositor when it switches the cameras: wait for it. */
    for(int i=0;i<40 && !interrupted && !compositor;i++) {
        char *text=command("pidof com.oculus.vrruntimeservice || true");char *end;long pid=strtol(text,&end,10);
        if(pid>1 && (!*end||*end=='\n'))compositor=(int)pid;g_free(text);
        if(!compositor)pause_ms(500);
    }
    if(!compositor){fail("Compositor not running");goto cleanup;}
    pause_ms(1500);
    if(interrupted||failed)goto cleanup;
    if(raw)raw_helper_start();
    gint64 settings_stamp=0;
    {
        char *c=quote(asset_colourc),*contexts=quote(asset_contexts),*options=colour_settings(&settings_stamp);
        char *source=g_strdup_printf("const OPTIONS=Object.assign(%s,{raw:%s,chip:%s,captureOnly:%s});\nconst C_SOURCE=%s;\nconst CONTEXT_SOURCE=%s;\n%s",
                                     options?options:"{}",raw?"true":"false",chip?"true":"false",capture?"true":"false",c,contexts,asset_colourjs);
        g_free(options);
        g_free(c);g_free(contexts);
        hook=load_script(device,compositor,source,&session);g_free(source);if(!hook)goto cleanup;
    }
    status="waiting for passthrough";save_status(NULL);
    g_print("Colour decoder loaded in the compositor (PID %d).\n",compositor);
    gint64 started=g_get_monotonic_time();
    while(!interrupted && !failed) {
        JsonNode *stats=rpc(hook,"stats","[]",NULL);if(!stats)break;
        JsonObject *obj=json_node_get_object(stats);
        if(!json_object_get_boolean_member(obj,"running")||json_object_get_int_member(obj,"managerErrors"))fail("Colour decoder stopped");
        JsonArray *contexts=json_object_get_array_member(obj,"contexts");int active=0;
        for(guint i=0;contexts && i<json_array_get_length(contexts);i++) {
            JsonObject *context=json_array_get_object_element(contexts,i);
            if(json_object_get_boolean_member(context,"cleaned"))continue;
            JsonObject *worker=json_object_get_object_member(context,"worker");
            if(json_object_get_int_member(context,"errors")||json_object_get_int_member(context,"glErrors")||
               (worker && json_object_get_boolean_member(worker,"failed")))fail("Colour decoder failed");
            if(json_object_get_int_member(context,"substitutedDraws"))active=1;
        }
        if(capture) {
            for(guint i=0;contexts && i<json_array_get_length(contexts);i++) {
                JsonObject *context=json_array_get_object_element(contexts,i);
                if(!json_object_get_boolean_member(context,"cleaned")&&json_object_get_boolean_member(context,"ready"))active=1;
            }
            if(active && strcmp(status,"colour pictures ready")){status="colour pictures ready";g_print("READY FOR PICTURES.\n");}
        }
        else if(active && strcmp(status,"colour active")){status="colour active";g_print("FULL-SIZE COLOUR ACTIVE.\n");}
        if(json_object_has_member(obj,"settings"))json_object_remove_member(obj,"settings");
        save_status(stats);json_node_free(stats);
        if(seconds && g_get_monotonic_time()-started>=seconds*1000000)break;
        if(raw)raw_helper_check();
        colour_pictures(capture,compositor);
        {
            gint64 stamp;char *options=colour_settings(&stamp);
            if(stamp!=settings_stamp && options) {
                char *args=g_strdup_printf("[%s]",options);
                rpc_soft=1;JsonNode *r=rpc(hook,"set",args,NULL);rpc_soft=0;
                if(r){g_print("Colour settings applied: %s\n",options);json_node_free(r);}
                g_free(args);
            }
            settings_stamp=stamp;g_free(options);
        }
        pause_ms(500);
    }
cleanup:
    g_print("Colour decoder cleanup: signal=%d sender=%d failed=%d\n",(int)stop_signal,(int)stop_sender,failed);
    cleaning=1;status="restoring colour";save_status(NULL);
    if(hook) {
        call(hook,"stop","[]");call(hook,"dispose","[]");
        frida_script_unload_sync(hook,NULL,NULL);g_object_unref(hook);hook=NULL;
    }
    raw_helper_stop();
    if(session){frida_session_detach_sync(session,NULL,NULL);g_object_unref(session);}
    if(device)g_object_unref(device);frida_device_manager_close_sync(manager,NULL,NULL);g_object_unref(manager);
    status=failed?"stopped after error":"stopped";save_status(NULL);close(lock);
    g_print("Colour decoder stopped; the compositor shows the cameras unchanged.\n");return failed?1:0;
}

static int rpc_self_test(void) {
    GPid child=0;GError *error=NULL;char *argv[]={"/system/bin/sleep","120",NULL};
    if(!g_spawn_async(NULL,argv,NULL,G_SPAWN_DO_NOT_REAP_CHILD,NULL,NULL,&child,&error)) {
        fail(error?error->message:"Cannot start owned test process");g_clear_error(&error);return 1;
    }
    FridaDeviceManager *manager=frida_device_manager_new();
    FridaDevice *device=frida_device_manager_get_device_by_type_sync(manager,FRIDA_DEVICE_TYPE_LOCAL,0,NULL,&error);
    FridaSession *session=NULL;FridaScript *script=NULL;
    if(device)script=load_script(device,child,"rpc.exports.echo=(n,data)=>({n,size:data?data.byteLength:0});",&session);
    else {fail(error?error->message:"No local device");g_clear_error(&error);}
    char bytes[65536]={0};GBytes *data=g_bytes_new(bytes,sizeof(bytes));
    if(script) for(int i=0;i<2000 && !failed;i++) {
        char args[32];snprintf(args,sizeof(args),"[%d]",i);
        JsonNode *result=rpc(script,"echo",args,(i%2)?data:NULL);
        if(!result)break;
        JsonObject *obj=json_node_get_object(result);
        if(json_object_get_int_member(obj,"n")!=i || json_object_get_int_member(obj,"size")!=((i%2)?65536:0))fail("RPC result or binary payload mismatched");
        json_node_free(result);
    }
    g_bytes_unref(data);cleaning=1;
    if(script){frida_script_unload_sync(script,NULL,NULL);g_object_unref(script);}
    if(session){frida_session_detach_sync(session,NULL,NULL);g_object_unref(session);}
    if(device)g_object_unref(device);frida_device_manager_close_sync(manager,NULL,NULL);g_object_unref(manager);
    kill(child,SIGTERM);waitpid(child,NULL,0);
    if(!failed)g_print("Passed 2000 native RPC round trips, including 1000 binary payloads. Only an owned sleep process was instrumented.\n");
    return failed?1:0;
}

int main(int argc,char **argv) {
    /* The devkit's private GLib allocator must be initialized before any g_* call. */
    setenv("TMPDIR",BASE,1);frida_init();
    double brightness=1,seconds=0,sharpness=1.5;int refresh=0,fast=1,check=0,calibration_json=0,rpc_test=0,ipd_only=0,test_pid=0,colour=0,colour_raw=0,colour_chip=0,colour_capture=0;
    const char *filter="linear",*aa="off";
    for(int i=1;i<argc;i++) {
        if(!strcmp(argv[i],"--status"))return remote_control(0);
        if(!strcmp(argv[i],"--stop"))return remote_control(1);
        if(!strcmp(argv[i],"--set")){if(i+2>=argc){fputs("Usage: --set <key> <value>\n",stderr);return 2;}return remote_set(argv[i+1],argv[i+2]);}
        if(!strcmp(argv[i],"--check-only")){check=1;continue;}
        if(!strcmp(argv[i],"--calibration-json")){calibration_json=1;continue;}
        if(!strcmp(argv[i],"--rpc-self-test")){rpc_test=1;continue;}
        if(!strcmp(argv[i],"--repair-ipd")){ipd_only=1;continue;}
        if(!strcmp(argv[i],"--test-cmodule")&&i+1<argc){test_pid=atoi(argv[++i]);continue;}
        if(!strcmp(argv[i],"--no-fast-mode")){fast=0;continue;}
        if(!strcmp(argv[i],"--colour")){colour=1;continue;}
        if(!strcmp(argv[i],"--raw")){colour_raw=1;continue;}
        if(!strcmp(argv[i],"--chip")){colour_chip=1;continue;}
        if(!strcmp(argv[i],"--capture-only")){colour_capture=1;continue;}
        if(!strcmp(argv[i],"--help")){puts("ir-headset [--seconds N] [--brightness 0..4] [--display-refresh 72|80|90|120] [--filter linear|cubic|sgsr] [--sgsr-sharpness 1..2] [--aa off|edge] [--pose-age 0..60 ms] [--frame-select closest|newest] [--denoise off|low|medium|high] [--brightness-match on|off] [--look grey|night|amber|blue|sepia|heat|rrggbb] [--fine-looks on|off] [--no-fast-mode] [--colour [--raw [--chip]|--capture-only]] [--status|--stop|--check-only|--repair-ipd] [--set brightness|filter|refresh|pose-age|frame-select|denoise|match|look <value>]");return 0;}
        if(i+1>=argc){fputs("Missing argument\n",stderr);return 2;}
        const char *name=argv[i++],*value=argv[i];char *end;
        if(!strcmp(name,"--filter")){filter=value;continue;}
        if(!strcmp(name,"--aa")){aa=value;continue;}
        if(!strcmp(name,"--frame-select")&&(!strcmp(value,"closest")||!strcmp(value,"newest"))){frame_select=value;continue;}
        if(!strcmp(name,"--denoise")&&(!strcmp(value,"off")||!strcmp(value,"low")||!strcmp(value,"medium")||!strcmp(value,"high"))){denoise=value;continue;}
        if(!strcmp(name,"--brightness-match")&&(!strcmp(value,"on")||!strcmp(value,"off"))){brightness_match=value;continue;}
        if(!strcmp(name,"--look")&&valid_look(value)){look=value;continue;}
        if(!strcmp(name,"--fine-looks")&&(!strcmp(value,"on")||!strcmp(value,"off"))){fine_looks=value;continue;}
        double n=strtod(value,&end);if(*end || !*value || !isfinite(n)){fputs("Invalid number\n",stderr);return 2;}
        if(!strcmp(name,"--brightness"))brightness=n;
        else if(!strcmp(name,"--seconds"))seconds=n;
        else if(!strcmp(name,"--sgsr-sharpness"))sharpness=n;
        else if(!strcmp(name,"--display-refresh") && (n==72||n==80||n==90||n==120))refresh=(int)n;
        else if(!strcmp(name,"--pose-age") && n>=0 && n<=60 && n==(int)n)pose_age_ms=(int)n;
        else{fputs("Unknown option\n",stderr);return 2;}
    }
    if(brightness<0||brightness>4||seconds<0||sharpness<1||sharpness>2||
       (refresh && refresh!=72 && refresh!=80 && refresh!=90 && refresh!=120)||
       (strcmp(filter,"linear")&&strcmp(filter,"cubic")&&strcmp(filter,"sgsr"))||(strcmp(aa,"off")&&strcmp(aa,"edge"))) {
        fputs("Invalid option value\n",stderr);return 2;
    }
    if(getuid()!=0){fputs("Temporary root is required; this controller does not run an exploit.\n",stderr);return 1;}
    struct statfs fs;if(statfs("/dev",&fs)||fs.f_type!=0x01021994){fputs("/dev must be tmpfs\n",stderr);return 1;}
    char *build=command("getprop ro.build.version.incremental");
    if(strcmp(build,BUILD)){g_free(build);fputs("Unsupported headset build\n",stderr);return 1;}g_free(build);
    if(colour_raw && !colour){fputs("--raw needs --colour\n",stderr);return 2;}
    if(colour_chip && !colour_raw){fputs("--chip needs --raw\n",stderr);return 2;}
    if(colour)return colour_main(seconds,colour_raw&&!colour_capture,colour_chip&&!colour_capture,colour_capture);
    IrCamera camera[4];if(!calibration(camera))return 1;
    if(rpc_test)return rpc_self_test();
    if(test_pid>1)return test_cmodule(test_pid);
    if(calibration_json) {
        JsonObject *obj=json_object_new();JsonArray *maps=json_array_new(),*poses=json_array_new(),*rotations=json_array_new();
        for(int eye=0;eye<2;eye++) {
            float sample[53*41*2];double pose[7],rotation[9];
            if(!ir_ray_map(&camera[2+eye],53,41,sample))return 1;
            char *encoded=g_base64_encode((guchar*)sample,sizeof(sample));json_array_add_string_element(maps,encoded);g_free(encoded);
            ir_camera_pose(&camera[2+eye],pose);ir_rotation(&camera[eye],&camera[2+eye],rotation);
            json_array_add_array_element(poses,numbers(pose,7));json_array_add_array_element(rotations,numbers(rotation,9));
        }
        json_object_set_array_member(obj,"sampleRayMaps",maps);json_object_set_array_member(obj,"cameraPoses",poses);
        json_object_set_array_member(obj,"rotations",rotations);
        JsonNode *node=json_node_new(JSON_NODE_OBJECT);json_node_take_object(node,obj);char *text=json_text(node);
        puts(text);g_free(text);json_node_free(node);return 0;
    }
    if(check){puts("Build, temporary root, tmpfs and per-headset factory calibration verified. No hooks installed.");return 0;}
    if(ipd_only) {
        GError *e=NULL;FridaDeviceManager *m=frida_device_manager_new();
        FridaDevice *d=frida_device_manager_get_device_by_type_sync(m,FRIDA_DEVICE_TYPE_LOCAL,0,NULL,&e);
        int c=d?process("com.oculus.vrruntimeservice"):0;
        if(d && c>0 && !failed)repair_ipd(d,c);else g_printerr("IPD overlay check skipped: %s\n",e?e->message:"no compositor");
        g_clear_error(&e);if(d)g_object_unref(d);frida_device_manager_close_sync(m,NULL,NULL);g_object_unref(m);
        return 0;
    }
    mkdir("/dev/quest3-ir-session",0755);mkdir(BASE,0700);chmod(BASE,0700);
    mkdir(FRAMES,0755);chmod(FRAMES,0755);umask(0077);
    int lock=open(BASE "/controller.pid",O_RDWR|O_CREAT|O_CLOEXEC,0600);
    if(lock<0||flock(lock,LOCK_EX|LOCK_NB)){fputs("Another headset controller is running\n",stderr);return 1;}
    lock_fd=lock;unlink(CONTROL);
    ftruncate(lock,0);dprintf(lock,"%d\n",getpid());
    char *existing=command("pidof irfeed 2>/dev/null || true");
    if(*existing){g_free(existing);fputs("Stop the existing laptop IR controller before starting headset IR.\n",stderr);close(lock);return 1;}g_free(existing);
    struct sigaction action={0};action.sa_sigaction=on_signal;action.sa_flags=SA_SIGINFO;
    sigemptyset(&action.sa_mask);sigaction(SIGINT,&action,NULL);sigaction(SIGTERM,&action,NULL);
    signal(SIGHUP,SIG_IGN);signal(SIGPIPE,SIG_IGN);
    save_status(NULL);
    int readers[2]={0,0};
    FridaDeviceManager *manager=frida_device_manager_new();FridaDevice *device=NULL;
    FridaSession *session=NULL,*mode_session=NULL;float *maps[2]={NULL,NULL};
    GError *error=NULL;
    for(int eye=0;eye<2;eye++) {
        maps[eye]=g_malloc(MAP_BYTES);
        if(!ir_ray_map(&camera[2+eye],640,512,maps[eye])){fail("Factory ray map is invalid");goto cleanup;}
    }
    if(interrupted)goto cleanup;
    g_print("Factory ray maps calculated locally for both eyes.\n");
    if(refresh && !display_override(refresh))goto cleanup;
    {char *out=command("runcon u:r:shell:s0 /system/bin/sh -c 'am broadcast -a com.oculus.vrpowermanager.prox_close >/dev/null; input keyevent KEYCODE_WAKEUP'");g_free(out);if(failed)goto cleanup;}
    device=frida_device_manager_get_device_by_type_sync(manager,FRIDA_DEVICE_TYPE_LOCAL,0,NULL,&error);
    if(!device){fail(error?error->message:"No local Frida device");g_clear_error(&error);goto cleanup;}
    int compositor=process("com.oculus.vrruntimeservice");if(failed)goto cleanup;
    if(fast) {
        int fidelity=process("trackingfidelityservice");if(failed)goto cleanup;
        mode=load_script(device,fidelity,asset_mode,&mode_session);if(!mode)goto cleanup;
        char *dump=command("runcon u:r:shell:s0 dumpsys oculus.internal.ITrackingFidelityService/default");
        GRegex *pattern=g_regex_new("worldTracking Translator:.*?MuxMode = (\\w+)",G_REGEX_DOTALL,0,NULL);GMatchInfo *match=NULL;
        char *name=NULL;if(g_regex_match(pattern,dump,0,&match))name=g_match_info_fetch(match,1);
        g_match_info_free(match);g_regex_unref(pattern);g_free(dump);
        if(!name || failed){g_free(name);fail("Cannot read original tracking mode");goto cleanup;}
        char *quoted=quote(name),*args=g_strdup_printf("[%s,60]",quoted);g_free(quoted);g_free(name);
        int ok=call(mode,"activate",args);g_free(args);if(!ok)goto cleanup;pause_ms(400);
    }
    int sensors=process("vendor.oculus.hardware.sensors@1.0-service");Buffer pool[26];
    if(failed||!buffers(sensors,pool))goto cleanup;
    g_print("Fresh sensor mapping: PID %d, 13 buffers per eye.\n",sensors);
    if(direct_ready(pool)) {
        direct_mode=1;ir_w=1280;ir_h=1024;
        g_print("IR source 1280x1024, read directly from the sensor service's copies.\n");
    } else {
    readers[0]=start_reader(sensors,"left",pool);readers[1]=start_reader(sensors,"right",pool+13);
    if(failed||!readers_advancing())goto cleanup;
    {struct stat l,r;
     if(stat(FRAMES "/left.raw",&l)||stat(FRAMES "/right.raw",&r)||l.st_size!=r.st_size||(l.st_size!=640*512&&l.st_size!=1280*1024)){fail("IR readers published unexpected frame sizes");goto cleanup;}
     if(l.st_size==1280*1024){ir_w=1280;ir_h=1024;}
     g_print("IR source %dx%d.\n",ir_w,ir_h);}
    }
    repair_ipd(device,compositor);if(failed)goto cleanup;
    {char *source=hook_source(camera,brightness,filter,sharpness,aa);hook=load_script(device,compositor,source,&session);g_free(source);if(!hook)goto cleanup;}
    for(int eye=0;eye<2;eye++) for(int offset=0;offset<MAP_BYTES;offset+=65536) {
        int length=MAP_BYTES-offset;if(length>65536)length=65536;
        GBytes *data=g_bytes_new((char*)maps[eye]+offset,length);char args[64];snprintf(args,sizeof(args),"[%d,%d]",eye,offset);
        JsonNode *result=rpc(hook,"setmapchunk",args,data);g_bytes_unref(data);if(!result)goto cleanup;json_node_free(result);
    }
    for(int eye=0;eye<2;eye++){g_free(maps[eye]);maps[eye]=NULL;}
    status="waiting for normal passthrough";save_status(NULL);
    g_print("Headset controller ready. No laptop heartbeat or ADB connection is required.\n");
    gint64 started=g_get_monotonic_time(),last_check=0;unsigned long long previous[2]={0,0};int stale=0;
    while(!interrupted && !failed) {
        apply_controls();if(failed)break;
        JsonNode *stats=rpc(hook,"stats","[]",NULL);if(!stats)break;
        JsonObject *obj=json_node_get_object(stats);
        if(!json_object_get_boolean_member(obj,"enabled")||json_object_get_int_member(obj,"errors"))fail("IR hook stopped; restoring RGB");
        if(json_object_get_int_member(obj,"substitutedDraws")) {
            if(strcmp(status,"IR active")){status="IR active";g_print("IR ACTIVE (headset-native).\n");}
        }
        save_status(stats);json_node_free(stats);
        gint64 now=g_get_monotonic_time();
        if(now-last_check>3000000) {
            unsigned long long value[2];int ok=direct_mode?direct_sequence(0,&value[0])&&direct_sequence(1,&value[1])
                                                     :read_sequence("left",&value[0])&&read_sequence("right",&value[1]);
            if(!ok || (last_check && (value[0]==previous[0]||value[1]==previous[1])))stale++;else stale=0;
            if(ok)memcpy(previous,value,sizeof(value));last_check=now;
            if(stale>=2)fail("IR reader stopped updating");
            for(int i=0;i<2;i++) if(readers[i]>0 && waitpid(readers[i],NULL,WNOHANG)==readers[i]){readers[i]=0;fail("IR reader exited");}
        }
        if(seconds && now-started>=seconds*1000000)break;
        pause_ms(500);
    }
cleanup:
    g_print("Controller cleanup: signal=%d sender=%d failed=%d seconds=%.3f\n",(int)stop_signal,(int)stop_sender,failed,seconds);
    cleaning=1;status="restoring RGB";save_status(NULL);
    if(hook) {
        call(hook,"stop","[]");
        for(int i=0;i<20;i++) {
            JsonNode *s=rpc(hook,"stats","[]",NULL);if(!s)break;
            int done=json_object_get_boolean_member(json_node_get_object(s),"cleaned");json_node_free(s);if(done)break;
            g_usleep(50000);pump();
        }
        call(hook,"dispose","[]");frida_script_unload_sync(hook,NULL,NULL);g_object_unref(hook);hook=NULL;
    }
    if(session){frida_session_detach_sync(session,NULL,NULL);g_object_unref(session);}
    if(mode){call(mode,"restore","[]");frida_script_unload_sync(mode,NULL,NULL);g_object_unref(mode);mode=NULL;}
    if(mode_session){frida_session_detach_sync(mode_session,NULL,NULL);g_object_unref(mode_session);}
    for(int eye=0;eye<2;eye++) {if(readers[eye]>0){kill(readers[eye],SIGTERM);waitpid(readers[eye],NULL,0);}g_free(maps[eye]);}
    release_display_guard();
    if(device)g_object_unref(device);frida_device_manager_close_sync(manager,NULL,NULL);g_object_unref(manager);
    status=failed?"stopped after error":"stopped";save_status(NULL);close(lock);
    g_print("Headset IR stopped; RGB hooks removed.\n");return failed?1:0;
}
