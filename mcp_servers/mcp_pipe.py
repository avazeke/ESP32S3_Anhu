import json
import logging
import os
import sys
import subprocess
import threading

import websocket

logging.basicConfig(
    level=logging.INFO,
    format='%(asctime)s - %(name)s - %(levelname)s - %(message)s'
)
logger = logging.getLogger('MCP_PIPE')

MCP_ENDPOINT = os.environ.get('MCP_ENDPOINT')
if not MCP_ENDPOINT:
    logger.error("MCP_ENDPOINT environment variable not set")
    sys.exit(1)


def run_pipe(server_script: str):
    logger.info("Connecting to WebSocket server...")
    try:
        ws = websocket.create_connection(MCP_ENDPOINT, timeout=30)
    except Exception as e:
        logger.error(f"Failed to connect to WebSocket server: {e}")
        sys.exit(1)
    logger.info("Successfully connected to WebSocket server")

    process = subprocess.Popen(
        [sys.executable, '-u', server_script],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        bufsize=0
    )
    logger.info(f"Started {server_script} process")

    stop_event = threading.Event()

    def read_from_process():
        while not stop_event.is_set():
            line = process.stdout.readline()
            if not line:
                stop_event.set()
                break
            message = line.decode('utf-8').strip()
            if message:
                logger.debug(f"Process -> Server: {message[:200]}")
                try:
                    ws.send(message)
                except Exception as e:
                    logger.error(f"Failed to send to server: {e}")
                    stop_event.set()
                    break

    reader_thread = threading.Thread(target=read_from_process, daemon=True)
    reader_thread.start()

    def read_stderr():
        while not stop_event.is_set():
            line = process.stderr.readline()
            if not line:
                break
            logger.info(f"Process stderr: {line.decode('utf-8').strip()}")

    stderr_thread = threading.Thread(target=read_stderr, daemon=True)
    stderr_thread.start()

    try:
        while not stop_event.is_set():
            try:
                ws.settimeout(1)
                message = ws.recv()
                if message:
                    logger.debug(f"Server -> Process: {message[:200]}")
                    process.stdin.write((message + '\n').encode('utf-8'))
                    process.stdin.flush()
            except websocket.WebSocketTimeoutException:
                continue
            except Exception as e:
                logger.error(f"WebSocket recv error: {e}")
                break
    finally:
        stop_event.set()
        ws.close()
        process.terminate()
        reader_thread.join(timeout=5)


if __name__ == "__main__":
    if len(sys.argv) < 2:
        print("Usage: python mcp_pipe.py <server_script.py>")
        sys.exit(1)

    run_pipe(sys.argv[1])