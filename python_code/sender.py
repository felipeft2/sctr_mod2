import random as rand
import socket
import time
import json
import math

UDP_IP = '127.0.0.1'
UDP_PORT = 5000

sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
for i in range(10):
    msg = json.dumps({
        'id': i,
        'rmsA': rand.randint(20, 100),
        'rmsB': rand.randint(20, 100),
        'rmsC': rand.randint(20, 100),
        'ts': rand.randint(1, int(1e8))   # microseconds
    })
    print(msg)
    sock.sendto(bytes(msg, 'utf-8'), (UDP_IP, UDP_PORT))
    # time.sleep(2)