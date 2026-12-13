#include <sys/socket.h>
#include <sys/un.h>
#include <sys/file.h>
#include <sys/wait.h>
#include <arpa/inet.h>
#include <fcntl.h>
#include <unistd.h>
#include <signal.h>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstddef>
#include <time.h>
#include <string>
static int fail(const char* e){printf("{\"ok\":false,\"error\":\"%s\",\"retry_mutation\":false}\n",e);return 1;}
static int connect_worker(const char* name){
 int fd=socket(AF_UNIX,SOCK_STREAM|SOCK_CLOEXEC,0);if(fd<0)return -1;
 sockaddr_un sa{};sa.sun_family=AF_UNIX;size_t n=strlen(name);if(n>sizeof(sa.sun_path)-2){close(fd);return -1;}
 memcpy(sa.sun_path+1,name,n);
 if(connect(fd,(sockaddr*)&sa,offsetof(sockaddr_un,sun_path)+1+n)<0){close(fd);return -1;}
 ucred cred{};socklen_t len=sizeof(cred);
 if(getsockopt(fd,SOL_SOCKET,SO_PEERCRED,&cred,&len)<0||cred.uid!=getuid()){close(fd);errno=EACCES;return -1;}
 timeval timeout{24,0};setsockopt(fd,SOL_SOCKET,SO_RCVTIMEO,&timeout,sizeof(timeout));setsockopt(fd,SOL_SOCKET,SO_SNDTIMEO,&timeout,sizeof(timeout));return fd;
}
static bool io(int fd,void* ptr,size_t n,bool send){char* p=(char*)ptr;while(n){ssize_t k=send?write(fd,p,n):read(fd,p,n);if(k<0&&errno==EINTR)continue;if(k<=0)return false;p+=k;n-=k;}return true;}
int main(int argc,char** argv){
 signal(SIGPIPE,SIG_IGN);
 if(argc!=4)return fail("worker_arguments");
 const char* action=argv[1];for(const char* p=action;*p;p++)if(!((*p>='a'&&*p<='z')||*p=='_'))return fail("invalid_action");
 const char* name=argv[2];const char* runtime=argv[3];
 const char* settings=getenv("OPENSTATION_SETTINGS_JSON");const char* args=getenv("OPENSTATION_ARGS_JSON");
 if(!settings||!args)return fail("missing_context");
 timespec now{};clock_gettime(CLOCK_MONOTONIC,&now);
 long long expires=(long long)now.tv_sec*1000000000LL+now.tv_nsec+(strcmp(action,"service_status")==0?4000000000LL:20000000000LL);
 std::string request="{\"action\":\""+std::string(action)+"\",\"settings\":"+settings+",\"args\":"+args+",\"expires\":"+std::to_string(expires)+"}";
 if(request.size()>1024*1024)return fail("request_too_large");
 int fd=connect_worker(name);
 if(fd<0){
  int lock=open("worker-start.lock",O_RDWR|O_CREAT|O_CLOEXEC,0600);if(lock<0)return fail("worker_lock");
  // Startup only; never retry a command after any bytes have been sent.
  bool locked=false;for(int i=0;i<80;i++){if(flock(lock,LOCK_EX|LOCK_NB)==0){locked=true;break;}usleep(25000);}
  if(!locked){close(lock);return fail("worker_start_busy");}
  fd=connect_worker(name);
  if(fd<0){
   pid_t pid=fork();if(pid==0){
    setsid();pid_t p=fork();if(p<0)_exit(1);if(p>0)_exit(0);
    int nullfd=open("/dev/null",O_RDWR);dup2(nullfd,0);dup2(nullfd,1);dup2(nullfd,2);
    for(int i=3;i<1024;i++)close(i);
    unsetenv("OPENSTATION_SETTINGS_JSON");unsetenv("OPENSTATION_ARGS_JSON");
    execl(runtime,runtime,"/system/bin","MusicAssistantPlugin","--worker",name,(char*)nullptr);_exit(127);
   }
   if(pid>0){int st;while(waitpid(pid,&st,0)<0&&errno==EINTR){}}
   for(int i=0;i<100&&fd<0;i++){usleep(25000);fd=connect_worker(name);}
  }
  close(lock);
 }
 if(fd<0)return fail("worker_unavailable");
 uint32_t size=htonl(request.size());
 if(!io(fd,&size,4,true)||!io(fd,&request[0],request.size(),true)||!io(fd,&size,4,false)){close(fd);return fail("worker_outcome_unknown");}
 size=ntohl(size);int exit_code=(size & 0x80000000U)?1:0;size &= 0x7fffffffU;if(!size||size>12000){close(fd);return fail("invalid_worker_response");}
 std::string response(size,'\0');bool ok=io(fd,&response[0],size,false);close(fd);
 if(!ok)return fail("worker_outcome_unknown");
 puts(response.c_str());return exit_code;
}
