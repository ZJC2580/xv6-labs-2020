// Buffer cache.
//
// The buffer cache is a linked list of buf structures holding
// cached copies of disk block contents.  Caching disk blocks
// in memory reduces the number of disk reads and also provides
// a synchronization point for disk blocks used by multiple processes.
//
// Interface:
// * To get a buffer for a particular disk block, call bread.
// * After changing buffer data, call bwrite to write it to disk.
// * When done with the buffer, call brelse.
// * Do not use the buffer after calling brelse.
// * Only one process at a time can use a buffer,
//     so do not keep them longer than necessary.


#include "types.h"
#include "param.h"
#include "spinlock.h"
#include "sleeplock.h"
#include "riscv.h"
#include "defs.h"
#include "fs.h"
#include "buf.h"

#define NBUCKET 13
#define HASH(blockno) ((blockno) % NBUCKET)

struct bucket {
  struct buf head;        // 这个桶的哑头节点
  struct spinlock lock;   // 这个桶的锁
};

struct {
  struct spinlock lock;   // 全局锁：S3 先用着，S4 改成"回收锁"
  struct buf buf[NBUF];
  struct bucket bucket[NBUCKET];
} bcache;

void
binit(void)
{
  struct buf *b;
  int i;

  initlock(&bcache.lock, "bcache");

  for(i = 0; i < NBUCKET; i++){
    initlock(&bcache.bucket[i].lock, "bcache.bucket");
    bcache.bucket[i].head.prev = &bcache.bucket[i].head;
    bcache.bucket[i].head.next = &bcache.bucket[i].head;
  }

  for(b = bcache.buf; b < bcache.buf + NBUF; b++){
    initsleeplock(&b->lock, "buffer");
    b->next = bcache.bucket[0].head.next;
    b->prev = &bcache.bucket[0].head;
    bcache.bucket[0].head.next->prev = b;
    bcache.bucket[0].head.next = b;
  }
}

// Look through buffer cache for block on device dev.
// If not found, allocate a buffer.
// In either case, return locked buffer.
static void
buptime(struct buf *b)
{
  acquire(&tickslock);
  b->timestamp = ticks;
  release(&tickslock);
}

static struct buf*
bget(uint dev, uint blockno)
{
  struct buf *b, *victim;
  int bid = HASH(blockno);
  int vbid, i;

  acquire(&bcache.lock);

  // 1. 只在目标桶里找
  for(b = bcache.bucket[bid].head.next; b != &bcache.bucket[bid].head; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      buptime(b);
      release(&bcache.lock);
      acquiresleep(&b->lock);
      return b;
    }
  }

  // 2. 所有桶里挑 refcnt==0 且 timestamp 最小的
  victim = 0;
  vbid = -1;
  for(i = 0; i < NBUCKET; i++){
    for(b = bcache.bucket[i].head.next; b != &bcache.bucket[i].head; b = b->next){
      if(b->refcnt == 0 && (victim == 0 || b->timestamp < victim->timestamp)){
        victim = b;
        vbid = i;
      }
    }
  }
  if(victim == 0)
    panic("bget: no buffers");

  // 3. 从原桶摘下，挂到目标桶的头上
  if(vbid != bid){
    victim->prev->next = victim->next;
    victim->next->prev = victim->prev;
    victim->next = bcache.bucket[bid].head.next;
    victim->prev = &bcache.bucket[bid].head;
    bcache.bucket[bid].head.next->prev = victim;
    bcache.bucket[bid].head.next = victim;
  }

  // 4. 填字段
  victim->dev = dev;
  victim->blockno = blockno;
  victim->valid = 0;
  victim->refcnt = 1;
  buptime(victim);

  release(&bcache.lock);
  acquiresleep(&victim->lock);
  return victim;
}

// Return a locked buf with the contents of the indicated block.
struct buf*
bread(uint dev, uint blockno)
{
  struct buf *b;

  b = bget(dev, blockno);
  if(!b->valid) {
    virtio_disk_rw(b, 0);
    b->valid = 1;
  }
  return b;
}

// Write b's contents to disk.  Must be locked.
void
bwrite(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("bwrite");
  virtio_disk_rw(b, 1);
}

// Release a locked buffer.
// Move to the head of the most-recently-used list.
void
brelse(struct buf *b)
{
  if(!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  acquire(&bcache.lock);
  b->refcnt--;
  buptime(b);
  release(&bcache.lock);
}

void
bpin(struct buf *b) {
  acquire(&bcache.lock);
  b->refcnt++;
  release(&bcache.lock);
}

void
bunpin(struct buf *b) {
  acquire(&bcache.lock);
  b->refcnt--;
  release(&bcache.lock);
}


