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
  int i, j;

  // 1. 快路径：只锁目标桶
  acquire(&bcache.bucket[bid].lock);
  for(b = bcache.bucket[bid].head.next; b != &bcache.bucket[bid].head; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      buptime(b);
      release(&bcache.bucket[bid].lock);
      acquiresleep(&b->lock);
      return b;
    }
  }
  release(&bcache.bucket[bid].lock);

  // 2. 慢路径：未命中，拿全局回收锁
  acquire(&bcache.lock);
  acquire(&bcache.bucket[bid].lock);

  // 重扫！放桶锁到拿全局锁之间，别人可能已经插入了同一块
  for(b = bcache.bucket[bid].head.next; b != &bcache.bucket[bid].head; b = b->next){
    if(b->dev == dev && b->blockno == blockno){
      b->refcnt++;
      buptime(b);
      release(&bcache.bucket[bid].lock);
      release(&bcache.lock);
      acquiresleep(&b->lock);
      return b;
    }
  }
  release(&bcache.bucket[bid].lock);

  // 3. 找 victim：一次只拿一个桶的锁
  for(i = 0; i < NBUCKET; i++){
    j = (bid + i) % NBUCKET;
    acquire(&bcache.bucket[j].lock);

    victim = 0;
    for(b = bcache.bucket[j].head.next; b != &bcache.bucket[j].head; b = b->next){
      if(b->refcnt == 0 && (victim == 0 || b->timestamp < victim->timestamp))
        victim = b;
    }

    if(victim){
      // 从桶 j 摘下
      victim->prev->next = victim->next;
      victim->next->prev = victim->prev;
      release(&bcache.bucket[j].lock);

      // 挂到目标桶并填字段
      acquire(&bcache.bucket[bid].lock);
      victim->next = bcache.bucket[bid].head.next;
      victim->prev = &bcache.bucket[bid].head;
      bcache.bucket[bid].head.next->prev = victim;
      bcache.bucket[bid].head.next = victim;

      victim->dev = dev;
      victim->blockno = blockno;
      victim->valid = 0;
      victim->refcnt = 1;
      buptime(victim);

      release(&bcache.bucket[bid].lock);
      release(&bcache.lock);
      acquiresleep(&victim->lock);
      return victim;
    }

    release(&bcache.bucket[j].lock);
  }

  panic("bget: no buffers");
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
  int bid;

  if(!holdingsleep(&b->lock))
    panic("brelse");

  releasesleep(&b->lock);

  bid = HASH(b->blockno);          // refcnt>0，blockno 不会变
  acquire(&bcache.bucket[bid].lock);
  b->refcnt--;
  buptime(b);
  release(&bcache.bucket[bid].lock);
}

void
bpin(struct buf *b) {
  int bid = HASH(b->blockno);
  acquire(&bcache.bucket[bid].lock);
  b->refcnt++;
  release(&bcache.bucket[bid].lock);
}

void
bunpin(struct buf *b) {
  int bid = HASH(b->blockno);
  acquire(&bcache.bucket[bid].lock);
  b->refcnt--;
  release(&bcache.bucket[bid].lock);
}


