#include "utils/daemon_instance_lock.hpp"
#include <sys/wait.h>
#include <cassert>
#include <cstdio>
using openstation::DaemonInstanceLock;
int main(int argc,char**argv){
 assert(argc==2); const char* path=argv[1];
 {
  DaemonInstanceLock owner; assert(owner.acquire(path));
  pid_t child=fork(); assert(child>=0);
  if(!child){DaemonInstanceLock other; bool ok=other.acquire(path); _exit(!ok&&(errno==EACCES||errno==EAGAIN)?0:1);}
  int st; assert(waitpid(child,&st,0)==child); assert(WIFEXITED(st)&&WEXITSTATUS(st)==0);
 }
 {DaemonInstanceLock next; assert(next.acquire(path));}
 int ready[2];assert(pipe(ready)==0); pid_t child=fork();assert(child>=0);
 if(!child){close(ready[0]);DaemonInstanceLock owner;assert(owner.acquire(path));write(ready[1],"x",1);for(;;)pause();}
 close(ready[1]);char c;assert(read(ready[0],&c,1)==1);close(ready[0]);
 kill(child,SIGKILL);int st;waitpid(child,&st,0);
 {DaemonInstanceLock after_crash;assert(after_crash.acquire(path));}
 unlink(path);puts("PASS: duplicate rejected; normal exit and crash release lock");
}
