/* Transport regressions, including short vectored writes across the header.
 * Multi-peer netlink: one peer slot (peers[0]) stands in for the old single
 * connection. */
#include <assert.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
static int send_calls, short_mode, check_unlocked;
static void check_repeat_locks(void);
static ssize_t test_sendmsg(int fd, const struct msghdr* msg, int flags) {
 if (check_unlocked) check_repeat_locks();
 send_calls++;
 if (!short_mode) return sendmsg(fd, msg, flags);
 if (send_calls == 1) { errno=EINTR; return -1; }
 if (send_calls == 2) { errno=EAGAIN; return -1; }
 struct iovec vec[2]; assert(msg->msg_iovlen <= 2);
 memcpy(vec,msg->msg_iov,msg->msg_iovlen*sizeof(*vec));
 size_t budget=send_calls == 3 ? 2 : send_calls == 4 ? 4 : 4096;
 size_t count=0;
 for (;count<msg->msg_iovlen && budget;count++) {
  if (vec[count].iov_len > budget) vec[count].iov_len=budget;
  budget-=vec[count].iov_len;
 }
 struct msghdr copy=*msg; copy.msg_iov=vec; copy.msg_iovlen=count;
 return sendmsg(fd,&copy,flags);
}
#define sendmsg test_sendmsg
#include "../netlink.c"
#undef sendmsg
static void check_repeat_locks(void) {
 /* Exercise the real send call, including its EAGAIN/short-write retries. */
 assert(pthread_mutex_trylock(&nl.lock)==0);
 pthread_mutex_unlock(&nl.lock);
 assert(pthread_mutex_trylock(&nl.peers[0].send_lock)==EBUSY);
}
static void repeat_policy(void) {
 int pair[2]; assert(socketpair(AF_UNIX,SOCK_STREAM,0,pair)==0);
 /* A guest: its one peer is the host (client id 0). */
 nl.role=NETLINK_ROLE_CLIENT; nl.local_client_id=1;
 nl.peers[0].fd=pair[0]; nl.peers[0].active=true; nl.connected_count=1;
 assert(worker_poll_wait()==200);
 assert(NetLink_requestInput(123));
 uint8_t got[9]; assert(recv(pair[1],got,sizeof(got),MSG_WAITALL)==sizeof(got));
 assert(worker_poll_wait()==50);
 nl.peers[0].req_sent.tv_sec--;
 check_unlocked=1; short_mode=1; send_calls=0;
 assert(repeat_input_request_peer(0));
 check_unlocked=0; short_mode=0;
 assert(recv(pair[1],got,sizeof(got),MSG_WAITALL)==sizeof(got));
 uint32_t frame; memcpy(&frame,got+5,4);
 assert(got[0]==CMD_INPUT_REQUEST && ntohl(frame)==123);
 pthread_mutex_lock(&nl.lock); store_player_input_locked(0,123,7,0); pthread_mutex_unlock(&nl.lock);
 assert(worker_poll_wait()==200);
 send_calls=0; assert(repeat_input_request_peer(0)); assert(send_calls==0);
 close(pair[1]); drop_peer(0,"repeat policy complete");
 puts("PASS idle poll stays 200 ms; pending requests use 50 ms; repeat writes release state lock and retain frame serialization");
}
static void vectors(void) {
 int pair[2]; assert(socketpair(AF_UNIX,SOCK_STREAM,0,pair)==0);
 nl.peers[0].fd=pair[0];
 const char payload[]="hello";
 for (int pass=0;pass<2;pass++) {
  short_mode=pass; send_calls=0;
  assert(write_framed(nl.peers[0].fd,CMD_DATA,payload,5,1));
  if (!pass) assert(send_calls==1);
  uint8_t got[10]; assert(recv(pair[1],got,sizeof(got),MSG_WAITALL)==10);
  const uint8_t expected[]={CMD_DATA,0,5,0,1,'h','e','l','l','o'};
  assert(!memcmp(got,expected,sizeof(got)));
 }
 short_mode=0; send_calls=0;
 assert(write_framed(nl.peers[0].fd,CMD_PING,NULL,0,0)); assert(send_calls==1);
 uint8_t ping[5]; assert(recv(pair[1],ping,5,MSG_WAITALL)==5);
 assert(ping[0]==CMD_PING);
 close(pair[1]); assert(!write_framed(nl.peers[0].fd,CMD_DATA,payload,5,1));
 close(pair[0]); nl.peers[0].fd=-1;
 puts("PASS vectored send: one call, short writes, EINTR/EAGAIN, empty payload, closed peer");
}
static void queue_reset(void) {
 nl.peers[0].fd=-1; nl.peers[0].active=true; nl.connected_count=1;
 const uint8_t stale[]={0xAA,0xBB}; queue_push(stale,2,0);
 nl.backpressure=true; drop_peer(0,"regression: old peer gone");
 NetLink_resetSync(); nl.peers[0].active=true; nl.connected_count=1;
 uint8_t got[8]; size_t len=0; assert(!NetLink_popPacket(got,sizeof(got),&len));
 assert(!nl.backpressure);
 const uint8_t fresh[]={0xCC}; queue_push(fresh,1,0);
 assert(NetLink_popPacket(got,sizeof(got),&len)); assert(len==1 && got[0]==0xCC);
 nl.peers[0].active=false; nl.connected_count=0;
 puts("PASS reconnect discards queued cable data and accepts only fresh packets");
}
static void input_retry(void) {
 char host[128],client[128];
 snprintf(host,sizeof(host),"/tmp/netlink-retry-%d-host",getpid());
 snprintf(client,sizeof(client),"/tmp/netlink-retry-%d-client",getpid());
 unsigned port=42000+(getpid()%15000);
 FILE* f=fopen(host,"w"); assert(f); fprintf(f,"role=host\nport=%u\n",port); fclose(f);
 f=fopen(client,"w"); assert(f); fprintf(f,"role=client\npeer=127.0.0.1\nport=%u\n",port); fclose(f);
 pid_t child=fork(); assert(child>=0);
 if (!child) {
  setenv("NETLINK_TEST_DROP_FIRST_UDP","3",1);
  assert(NetLink_configure(client)); assert(NetLink_start());
  for (int i=0;i<300 && !NetLink_isConnected();i++) usleep(10000);
  assert(NetLink_isConnected()); usleep(800000);
  for (unsigned i=100;i<104;i++) { assert(NetLink_sendInput(i,i)); usleep(20000); }
  sleep(1); NetLink_stop(); _exit(0);
 }
 assert(NetLink_configure(host)); assert(NetLink_start());
 for (int i=0;i<300 && !NetLink_isConnected();i++) usleep(10000);
 assert(NetLink_isConnected()); usleep(150000); assert(NetLink_requestInput(100));
 usleep(150000); assert(!NetLink_getRemoteInput(100,NULL));
 uint32_t buttons=0;
 for (int i=0;i<200 && !NetLink_getRemoteInput(100,&buttons);i++) usleep(10000);
 assert(NetLink_getRemoteInput(100,&buttons) && buttons==100);
 pthread_mutex_lock(&nl.lock); assert(!nl.peers[0].req_pending); pthread_mutex_unlock(&nl.lock);
 NetLink_stop(); int status; assert(waitpid(child,&status,0)==child);
 assert(WIFEXITED(status) && WEXITSTATUS(status)==0);
 unlink(host); unlink(client);
 puts("PASS a request arriving before production recovers a frame whose UDP copies are dropped");
}
int main(int argc,char** argv) {
 assert(argc==2);
 if (strcmp(argv[1],"retry")) NetLink_configure(NULL);
 if (!strcmp(argv[1],"vectors")) vectors();
 else if (!strcmp(argv[1],"queue")) queue_reset();
 else if (!strcmp(argv[1],"repeat-policy")) repeat_policy();
 else { assert(!strcmp(argv[1],"retry")); input_retry(); }
 return 0;
}
