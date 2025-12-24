<?php
define("MAX_CACHE_FILE_SESSITION", 100000);
define("MAX_CACHE_FILE_BOLOCK_SIZE", 102); 
define("MAX_CACHE_FILE_BOLOCK_CUNTE", 1); // 5kb par user
 
function print_nl($text)
{
    echo $text . "<br/>";
}

class MyFileSessionHandler implements SessionHandlerInterface {
    private $savePath;
    private $size;

    public function open($savePath, $sessionName) : bool {
        $this->savePath = $savePath;
        if (!is_dir($this->savePath)) {
            mkdir($this->savePath, 0777, true);
        }
        if (mem_fs_init($this->savePath, MAX_CACHE_FILE_SESSITION, MAX_CACHE_FILE_BOLOCK_SIZE, MAX_CACHE_FILE_BOLOCK_CUNTE) == 0)
        {
            echo "[*] mem_fs_init failed.\n";
            return false;
        }
        $this->size = (MAX_CACHE_FILE_BOLOCK_SIZE * MAX_CACHE_FILE_BOLOCK_CUNTE) * MAX_CACHE_FILE_SESSITION;
        
        print_nl("[*] Session save path: $this->savePath");
        print_nl("[*] Session size: $this->size bytes");
        return true;
    }

    public function close() : bool {
        return true;
    }

    function pop($name, $data, $size, $ret)
    {
        if (($ret === 0) and strlen($data) == $size) {
            
            if(!file_put_contents("$this->savePath/sess_$name", $data)) echo "[*] not pop file seve.\n";
            else print_nl("[*] pop file saved: $name");
            return true;
        }
        echo "[*] pop delete failed.\n";
        var_dump($name, $data, $size, $ret);
        return false;
    }

    public function read($id) : string|false {
        $file = "$this->savePath/sess_$id";
        $data = mem_fs_read($id);
        if (!$data) {
            print_nl("[*] mem_fs_read cache failed, trying to read from file: $file");
            $data = @file_get_contents($file);
            if ($data === false) {
                $data = '';
            }

            while (mem_fs_write($id, $data) != 0) {
                if (!$this->pop(...mem_fs_pop())) break;
            }
        } 

        return $data;
    }

    public function write($id, $data): bool {
        if (strlen($data) > $this->size) 
        {
            if(!file_put_contents("$this->savePath/sess_$id", $data))
            {
                echo "[*] write failed.\n";
                return false;
            }
            return true;
        }

        $inset = false;
        while (mem_fs_write($id, $data) != 0) {
            $inset = true;
            if (!$this->pop(...mem_fs_pop())) 
            {
                $inset = false;
                break;
            }
        }

        if (!$inset)
        {
            if(!file_put_contents("$this->savePath/sess_$id", $data))
            {
                echo "[*] write failed.\n";
                return false;
            }
            
        }
        print_nl("[*] write session data for id: $id");
        return true;
    }

    public function destroy($id) : bool  {
        $file = "$this->savePath/sess_$id";
        if (file_exists($file)) {
            if (!unlink($file)) return false;
        }
        if(mem_fs_delete($id) != 0) return false;
        print_nl("[*] Session destroyed for id: $id");
        return true;
    }

    public function gc($maxlifetime) :int|false {
        $i = 0;
        foreach (glob("$this->savePath/sess_*") as $file) {
            if (filemtime($file) + $maxlifetime < time() && file_exists($file)) {
                if (!unlink($file)) return false;
                if(mem_fs_delete(basename($file)) != 0) return false;
                print_nl("[*] Session garbage collected for file: $file");
                $i++;
            }
        }
        return $i;
    }
}

// Custom session save path
$customPath = __DIR__ . "/sessions";  // yahan apna path set karein
if (!is_dir($customPath)) {
    mkdir($customPath, 0777, true);
}

// Save path PHP ko batana hoga
session_save_path($customPath);

// Register custom handler
$handler = new MyFileSessionHandler();
session_set_save_handler($handler, true);
session_start();
echo "<pre>";

if (!isset($_SESSION['user'])) {
    $_SESSION['user'] = rand(111,999);
}

print_r($_SESSION);
echo "rand Session set: " . $_SESSION['user'];
