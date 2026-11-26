/* A slow manifest must not get a new budget for each record. */
#include <assert.h>
#include "../app/netsetup.c"
int main(void) {
 int pair[2]; assert(socketpair(AF_UNIX,SOCK_STREAM,0,pair)==0);
 pid_t child=fork(); assert(child>=0);
 if (!child) {
  close(pair[0]);
  uint32_t hdr[5]={htonl(CORE_MAGIC),htonl(3),0,0,0};
  assert(send(pair[1],hdr,sizeof(hdr),MSG_NOSIGNAL)==sizeof(hdr));
  CoreWire w={0};
  for (int i=0;i<3;i++) {
   usleep(80000);
   if (send(pair[1],&w,sizeof(w),MSG_NOSIGNAL)<0) break;
  }
  close(pair[1]); _exit(0);
 }
 close(pair[1]); NS_CoreInfo out[3]; bool enabled,forced; uint32_t instanced;
 int64_t start=core_now_ms();
 int n=recv_manifest_to(pair[0],out,3,start+180,&enabled,&forced,&instanced);
 int64_t elapsed=core_now_ms()-start;
 assert(n==-1); assert(elapsed>=150 && elapsed<300);
 close(pair[0]); int status; waitpid(child,&status,0); assert(WIFEXITED(status) && !WEXITSTATUS(status));
 /* Data already buffered after the deadline must not revive the exchange. */
 assert(socketpair(AF_UNIX,SOCK_STREAM,0,pair)==0);
 uint8_t value=1,got=0; assert(write(pair[1],&value,1)==1);
 assert(!io_all_until(pair[0],&got,1,false,core_now_ms()-1));
 assert(io_all_until(pair[0],&got,1,false,core_now_ms()+100)); assert(got==1);
 close(pair[0]); close(pair[1]);
 printf("PASS manifest's absolute deadline stopped a slow exchange after %lld ms\n",(long long)elapsed);
 return 0;
}
