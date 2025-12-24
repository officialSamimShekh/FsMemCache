
phpize --clean
#make clean

phpize
./configure --enable-mysmfile
make
clear
sudo make install
php -d extension=memfs.so -m | grep memfs