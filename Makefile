# Copyright (c) 2021-2026 Praveen Vaddadi. MIT License.
CC      = gcc
CFLAGS  = -O3 -pthread -fPIC

all: libspaces.a libspaces.so

spaces.o: spaces.c
	$(CC) $(CFLAGS) -c $< -o $@

libspaces.a: spaces.o
	ar rc $@ $< && ranlib $@

libspaces.so: libspaces.a
	$(CC) -shared -o $@ -Wl,--whole-archive $< -Wl,--no-whole-archive -lpthread

test: libspaces.a
	@printf '#include<stdio.h>\n#include<stdlib.h>\n#include<string.h>\n#include<pthread.h>\nstatic void*w(void*a){void*p[1000];int i;for(i=0;i<1000;i++){p[i]=malloc((i%%512)+1);memset(p[i],0xAB,(i%%512)+1);}for(i=0;i<1000;i++)free(p[i]);void*c=calloc(64,sizeof(int));free(c);void*r=malloc(100);r=realloc(r,200);free(r);void*a2=NULL;if(posix_memalign(&a2,256,128)!=0)return NULL;free(a2);void*b=malloc(1<<20);memset(b,0xCD,1<<20);free(b);return NULL;}int main(){pthread_t t[8];int i;for(i=0;i<8;i++)pthread_create(&t[i],NULL,w,NULL);for(i=0;i<8;i++)pthread_join(t[i],NULL);printf("PASS\\n");return 0;}\n' > /tmp/_st.c && $(CC) $(CFLAGS) /tmp/_st.c -Wl,--whole-archive libspaces.a -Wl,--no-whole-archive -lpthread -o /tmp/_st && /tmp/_st && rm -f /tmp/_st /tmp/_st.c

bench: libspaces.so
	@./bench.sh

bench-all: libspaces.so
	@./bench.sh -a -T

clean:
	rm -f spaces.o libspaces.a libspaces.so

.PHONY: all test bench bench-all clean
