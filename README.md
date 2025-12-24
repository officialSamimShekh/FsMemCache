# LRU + Hash Table based Shared Memory Cache
---

# Setup

`c/make.sh` script ko run karke module build kiya jaa sakta hai. aur install kiya jaa sakta hai.

### Steps:

```bash
cd c
./make.sh
php -d extension=memfs.so -m | grep memfs
```

Agar build sahi ho jaata hai to last me aapko kuch is tarah ka output dikhega:

```
Installing shared extensions:     /usr/lib/php/20240924/
memfs
```

Iska matlab hai ki **memfs extension successfully build ho chuka hai**

---

### `mem_fs_init`

**Signature:**

```php
mem_fs_init(string $path, int $max_files, int $block_size, int $blocks_per_file): int
```

**Arguments:**

* `$path` → Shared memory key generate karne ke liye file path.
* `$max_files` → Maximum files jo FS me store ho sakti hain.
* `$block_size` → Ek block ka size (bytes).
* `$blocks_per_file` → Har file ke liye maximum blocks.

**Return:**

* `0` → failure
* `1` → existing shared memory attach hua
* `2` → nayi shared memory create hui

---

### `mem_fs_write`

**Signature:**

```php
mem_fs_write(string $filename, string $data): int
```

**Arguments:**

* `$filename` → File ka naam.
* `$data` → File ka content.

**Return:**

* `0` → success
* `-1` → file create fail
* `-2` → no free blocks

---

### `mem_fs_read`

**Signature:**

```php
mem_fs_read(string $filename): string|false
```

**Arguments:**

* `$filename` → Read karne wali file ka naam.

**Return:**

* File content as string, ya `false` agar file nahi mili

---

### `mem_fs_delete`

**Signature:**

```php
mem_fs_delete(string $filename): int
```

**Arguments:**

* `$filename` → Delete karne wali file ka naam.

**Return:**

* `0` → deleted
* `-1` → file not found

---

### `mem_fs_pop`

**Signature:**

```php
mem_fs_pop(): array
```

**Arguments:**

* None

**Return (associative array):**

```php
[
    "name" => "file_name",      // deleted file ka naam
    "data" => "file_content",   // deleted file ka content
    "size" => 123,              // bytes read
    "ret"  => 0                 // 0 = success, -1 = empty/error
]
```

---

### `mem_fs_exists`

**Signature:**

```php
mem_fs_exists(string $filename): bool
```

**Arguments:**

* `$filename` → Check karne wali file ka naam

**Return:**

* `true` → file exists
* `false` → file nahi hai



| Function          | Return type (PHP side) | Matlab                                                 |
| ----------------- | ---------------------- | ------------------------------------------------------ |
| **mem_fs_init**   | `int`                  | `0 = fail`, `1 = attached existing`, `2 = created new` |
| **mem_fs_write**  | `int`                  | `0 = success`, `-1 = fail create`, `-2 = no blocks`    |
| **mem_fs_read**   | `string \| false`      | File ka content string, ya `false` agar nahi mila      |
| **mem_fs_delete** | `int`                  | `0 = deleted`, `-1 = not found`                        |
| **mem_fs_pop**    | `array`                | Assoc array → `{ name, data, size, ret }`              |
| **mem_fs_exists** | `bool`                 | `true = file exists`, `false = nahi`                   |

mem_fs_pop Assoc array → `{ name, data, size, ret }`                            
• **name** → delete hone wale file ka naam                           
• **data** → us file ka content (raw data string)                    
• **size** → file data ka size (bytes), C-level tracking ke liye     
• **ret** → `0 = success`, `-1 = empty/error`    

# LRU + Hash Table based Shared Memory Cache  
ye ek LRU + hash table based design hai jo multi-process ke liye best hai, kyunki har jagah lock ka support hai.  

## LRU (Least Recently Used) ka ek faida ye hai:  
- maan lo user session file A, fir B, C, D server pe store hain.  
- agar pehle request A ke liye aayi thi, lekin uske baad A dobara use nahi hua,  
- to hum pop se A ko cache se hata sakte hain.  
- aur jab naya file aata hai to use top (recent position) me add kar dete hain.  

is tarah cache hamesha recent request wale data ko fast access ke liye rakhta hai,  
aur purana, be-useful data apne aap nikal jata hai.  

# Hash table + doubly linked list ka logic  
Hash table alag se rakha gaya hai jaise MySQL ka index.  
String file name ko hash function se convert kiya jaata hai aur hash table me index store hota hai.  
Iska faida ye hai ki direct lookup O(1) me ho jata hai bina poore file list ko traverse kiye.  

## Doubly linked list (LRU list) bhi maintain ki jaati hai:  
- Ye file entries ko recent usage ke order me link karti hai (head = most recently used, tail = least recently used).  
- Hash table se milne ke baad, LRU list ko update karna fast hota hai, aur pop karne me tail file ko directly hata sakte hain.  

## Combination ka fayda:  
- Hash table se fast index lookup (O(1)) milta hai.  
- Doubly linked list se recently used order track hota hai, aur pop old files easy hota hai.  
- Multi-process environment me, locks ke saath ye structure safe aur efficient rehta hai.  

# Example  
Files: A, B, C, D  
User request B → B ko LRU head me le jaate hain  
Agar cache full ho jaaye → tail (A) ko pop kar sakte hain  
Hash table se B direct mil gaya → O(1) lookup  

# Dynamic file size support  

Ek file multiple blocks me store ho sakti hai.  
Zarurat ke hisab se new blocks allocate kiye ja sakte hain.  
LRU / Pop ke saath compatible:  
Jab file delete/pop hoti hai → fs_free_block_chain use karke poore block chain ko free kar dete hain.  

# Memory efficient  

Fixed-size blocks me data store karna simple aur predictable memory allocation deta hai.  
Multi-process me safe, kyunki har block ko individual lock ke saath manipulate kiya ja sakta hai  

# mem_fs_init  

| Argument          | Type     | Description                                                            |
| ----------------- | -------- | ---------------------------------------------------------------------- |
| `path`            | `string` | Shared memory ke liye unique file path, `ftok()` ke liye use hota hai. |
| `max_files`       | `int`    | Maximum number of files jo memory me store ho sakte hain.              |
| `block_size`      | `int`    | Ek single data block ka size (bytes me).                               |
| `blocks_per_file` | `int`    | Ek file ke liye allocate kiye jaane wale maximum blocks ki sankhya.    |

# Size allocation  

size allocation ke bare me ek zaruri baat hai: blocks_per_file har file ko maximum kitne blocks mil sakte hain, ye is parameter se define hota hai. File ka data kitna bhi ho sakta hai, lekin ye ensure karna zaruri hai ki total file size block_size * blocks_per_file se zyada na ho.  

block_size aur blocks_per_file ko professional tareeke se set karna chahiye. Jaise agar max_files = 10 hai aur aap chahte hain ki ek file me sirf 1kb ka data ho, to block_size minimum value ka ho sakta hai, jaise 100, 50, ya 30 bytes taki last block ke end me free jagah kam bache.  

max_files ko calculate karte waqt maximum total data size dhyan me rakhna chahiye, taki mem_fs_write -1 na return kare de. to file entry limit, chahe file data me jagah available ho file max_files ban gaya hai to nahi bane ga -1 return hoga. samjho, agar kuch files chhoti hain aur kuch maximum size ki hain, to bhi memory allocation balance me rahega aur ( mem_fs_write -1 ) errors kam honge.  

Ek important baat: agar mem_fs_init se ek baar memory allocation ho jata hai, to dhyaan rakhein ki uske parameters (max_files, block_size, blocks_per_file) dobara change na karein. Agar aap parameters badal kar dobara attach karne ki koshish karenge, to shared memory se attach nahi hoga aur -1 error milega. Size sirf ek hi baar define kiya ja sakta hai, uske baad aap us content ko use kar sakte ho.  

# Shared memory resize/delete  

Tumhara sawal ho sakta hai ki hum size ko kaise bada kar sakte hain? Iska jawab hai: ya to naya key banana padega, ya phir purana shared memory file ko delete karna padega.  

Agar naya key bana rahe ho to pehle purana file delete karo. ipcs -m se dekh sakte ho ki kaun-kaun se shared memory segments active hain, aur unmein se kaunsa aapka hai. Uske <shmid> ke through delete kar do ((ipcrm -m shmid) se delete command use karo).  

Uske baad mem_fs_init firse memory create kar dega jab aapka code run hoga. Agar aapko saare shared memory segments ek saath delete karne hain to ipcrm --all se saari shared memory clear ho jaati hai.  

# Free block allocation optimization  

Isme hash table to hai, lekin fs_alloc_block free block dhoondhne ke liye max_blocks loop use karta hai — jo kaafi slow hai. Isko fast banaya ja sakta hai ek simple free_blocks pointer/stack se: saare free blocks ko ek linked-list (next pointer) me maintain karo aur allocate karte waqt head se ek block nikaal lo — isse allocation O(1) ho jaayegi. Maje ki baat ye hai ki jab blocks already linked-list me hain to bas ek head pointer rakhna hi kaafi hai, pura loop chalane ki zarurat nahi padegi.  

# Note  
Aap poochoge — maine yeh kyun nahi kiya? Jawaab: yeh production-level implementation nahi hai, balki interview/demo ke liye banaya gaya tha, taaki C, C++ aur PHP extension banane ka mera knowledge dikh sake.  

Is design ko aur bhi sudhaara ja sakta hai — jaise shared memory segments ko dynamically delete/resize karna, file entry count aur total memory ko runtime par badaana, waqera. Aur maine yeh system sessions ko dhyaan me rakhkar banaya hai, isliye PHP wrapper ke saath ek simple implementation di gayi hai taaki asaani se dikhaya ja sake ki ise kaise use karna hai.  
