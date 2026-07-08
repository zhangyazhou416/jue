import jue

def main():
    ipc = jue.IpcBuf()

    key = 0xdada
    nbufs = 8
    bufsz = 2**20
    nreaders = 2

    ipc.create(key, nbufs, bufsz, nreaders)
    ipc.connect(key)



    ipc.disconnect()
    ipc.destroy()


if __name__ == "__main__":
    main()