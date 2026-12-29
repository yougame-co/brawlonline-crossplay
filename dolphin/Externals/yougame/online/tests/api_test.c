#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "yougame_online.h"
#if YG_MATCH_GUEST_ROOM != 1 || YG_MATCH_ACCOUNT_AUTO != 1 || YG_MATCH_TICKET_ACCOUNT != 1
#error "Missing room or automatic account support"
#endif
#include <assert.h>
#include <stdio.h>
static void staging_env(const char *value) {
#ifdef _WIN32
  assert(_putenv_s("YOUGAME_STAGING",value)==0);
#else
  assert((*value?setenv("YOUGAME_STAGING",value,1):unsetenv("YOUGAME_STAGING"))==0);
#endif
}
#ifndef _WIN32
static void *legacy_reader(void *arg) {
  int v = *(const char *)arg - '0';
  const yg_match_api *m = yg_online_match();
  const yg_host *h = yg_online_host();
  int i;
  for (i=0;i<100;i++) {
    assert(m && m==yg_online_match() && m->cancel && !m->set_report && !m->set_abort);
    assert((m->next!=NULL)==(v>=2) && (m->hold!=NULL)==(v>=3));
    assert(h && h==yg_online_host() && h->close && !h->relay && (h->connects!=NULL)==(v>=2));
  }
  return NULL;
}
#endif
int main(int argc,char** argv) {
#ifndef _WIN32
  if (argc>1 && argv[1][0]=='v') {
    pthread_t readers[8];
    int i;
    for(i=0;i<8;i++) assert(!pthread_create(&readers[i],NULL,legacy_reader,argv[1]+1));
    for(i=0;i<8;i++) assert(!pthread_join(readers[i],NULL));
  }
#endif
  const yg_match_api* m=yg_online_match();
  const yg_pool_api* pool=yg_online_pool();
  const int v1_pool=argc>1 && !strcmp(argv[1],"v3");
  assert((pool!=NULL)==(argc==1 || v1_pool));
  if (v1_pool) {
    assert(pool->close && !pool->open_seat);
  } else if (pool) {
    typedef const yg_pool_api* (*pool_fn)(int);
    pool_fn entry;
    void* symbol=yg_online_symbol("yougame_online_pool");
    memcpy(&entry,&symbol,sizeof entry);
    assert(!entry(0) && entry(1)==pool && entry(2)==pool && !entry(3));
    assert(pool->open_seat && !pool->open_seat(NULL,NULL,NULL));
    assert(!pool->open(NULL,NULL) && !pool->submit(NULL,NULL) && !pool->read(NULL,NULL));
  }
  {
    char hex[65]="unchanged";
    assert(YG_MATCH_PAIR_ID && yg_online_pair_id(NULL)==-1);
    if (argc>1) assert(yg_online_pair_id(hex)==-1 && !hex[0]);
    assert(YG_MATCH_CUP_CODE && !yg_online_cup_code(NULL));
    { char code[13]="unchanged"; assert(!yg_online_cup_code(code) && !code[0]); }
    assert(YG_MATCH_PAIR && !yg_online_pair_key(NULL));
    if (argc>1) assert(!yg_online_pair_key(hex) && !hex[0]);
  }
  assert(YG_MATCH_ROOM_LOBBY && !yg_online_room_command("team",1,0,NULL));
  assert((yg_online_symbol("yougame_online_room_command")!=NULL)==(argc==1));
  assert(YG_MATCH_COMPARED && !yg_online_compared(0,0));
  assert((yg_online_symbol("yougame_online_compared")!=NULL)==(argc==1));
  assert(YG_MATCH_SIGNED_TEAMS && yg_online_signed_teams()==(argc==1));
  assert(YG_MATCH_GUEST_DIRECT && yg_online_guest_direct()==(argc==1));
  assert(!strcmp(YG_MATCH_MODE_DIRECT,"direct") && !strcmp(YG_MATCH_MODE_CREATE_ROOM,"create_room"));
  assert((yg_online_symbol("yougame_online_staging")!=NULL)==(argc==1));
  staging_env("1");
  assert(yg_online_staging_resolve(0)==1 && yg_online_staging_resolve(-1)==1);
  staging_env("01");
  assert(yg_online_staging_resolve(0)==0 && yg_online_staging_resolve(1)==1);
  staging_env("");
  if (argc>1) assert(yg_online_staging_resolve(-1)==0); /* no library or missing export */
  yg_online_replay_root(NULL); /* safe with an old or absent library */
  if (argc>1 && argv[1][0]=='v') {
    assert(m && m->cancel && (m->hold!=NULL)==(argv[1][1]>='3'));
    assert(!m->set_report && !m->set_abort);
    if (argv[1][1]=='4') assert(m->take_omc1 && m->take_omc1(NULL,NULL,NULL)==4);
    else assert(!m->take_omc1);
    if (argv[1][1]=='1') assert(!m->next);
    else assert(m->next && m->next(NULL,NULL)==17);
    return 0;
  }
  if (argc>1) {assert(!m);puts("match loader without library: ok");return 0;}
  assert(m && yg_online_host() && yg_online_symbol("yougame_online_replay_root"));
  {
    typedef const yg_match_api* (*entry_fn)(int);
    entry_fn entry;
    void* symbol=yg_online_symbol("yougame_online_match");
    memcpy(&entry,&symbol,sizeof entry);
    assert(entry(3)==m && entry(2)==m && entry(1)==m && !entry(0) && entry(4)==m && entry(5)==m && !entry(6));
  }
  assert(m->set_report && m->set_abort && !m->set_report(NULL,NULL,0) && !m->set_abort(NULL));
  assert(offsetof(yg_match_api,set_report)==offsetof(yg_match_api,take_omc1)+sizeof m->take_omc1);
  assert(m->find && m->cancel && m->take_match && m->link && m->status && m->receipt && m->match_over && m->next && m->hold && m->enable_omc1 && m->take_omc1);
  {
    char text[1024];
    assert(m->status(text,sizeof text)>0 && strstr(text,"\"phase\":\"idle\""));
    assert(strstr(text,"\"queued\":false"));
    assert(m->status(text,1)<0 && !m->take_match(text,sizeof text) && !m->link(text));
    m->hold(1);m->hold(0);m->cancel();m->match_over();m->receipt(NULL,0);
  }
  {
    static yg_match_event ev;
    char link[64];
    ev.ticket_len=5;memset(ev.ticket,'x',sizeof ev.ticket);
    assert(m->next(&ev,link)==YG_MATCH_NOTHING || ev.kind==YG_MATCH_STATUS);
    assert(ev.ticket_len==0 && ev.ticket[0]==0 && ev.ticket[sizeof ev.ticket-1]==0 && !strcmp(ev.phase,"idle"));
    assert(m->next(NULL,link)==YG_MATCH_NOTHING);
  }
  assert(!strcmp(YG_MATCH_MODE_QUEUE,"queue") && !strcmp(YG_MATCH_MODE_FRIEND,"friend") && !strcmp(YG_MATCH_MODE_ROOM,"room") && !strcmp(YG_MATCH_MODE_INVITE,"invite"));
  puts("match C ABI and local loader: ok");return 0;
}
