# P4 Function EV / S3 Korvo-2 V3 with ADF. Run via Thonny or mpremote. See README.md.
# Mic and speaker. Offline check first. Only opt in on a private console. Check NTP, account and network.
import time
import adf

adf.set_verbose(False)


def on_xiaozhi_event(ev):
    if ev[1] == adf.AGENT_EVT_SPEAKING:
        print('Agent speaking')
    elif ev[1] == adf.AGENT_EVT_VOLUME:
        print('MCP volume requested', ev[4])
    elif ev[1] == adf.AGENT_EVT_FINISHED:
        print('Agent response finished. DAC volume', adf.master_volume())


def chat(session, mode):
    import sys
    import select
    commands = select.poll()
    commands.register(sys.stdin, select.POLLIN)
    with session as agent:
        if mode == 'xiaozhi':
            agent.on_event(on_xiaozhi_event)
            for retry in range(13):
                code = agent.activate()
                if code is None:
                    break
                if retry == 12:
                    raise OSError('Xiaozhi activation timed out')
                print('Waiting for Xiaozhi activation', code)
                time.sleep_ms(10000)
        if mode == 'coze':
            agent.on_event(lambda ev: print(ev[5], end='') if ev[1] == adf.AGENT_EVT_TEXT else None)
            print('Send t for a text question')
        opened = listening = False
        agent.start()
        print('Agent starting. Send c to interrupt, s for one JPEG, q to quit')
        start = time.ticks_ms()
        previous = None
        while time.ticks_diff(time.ticks_ms(), start) < 90000:
            adf.poll()
            state = agent.state()
            if state != previous:
                print('Agent state', state)
                previous = state
            if state in (adf.AGENT_ERROR, adf.AGENT_DISCONNECTED):
                raise OSError('Agent disconnected. Check account and network, then rerun')
            command = sys.stdin.read(1) if commands.poll(50) else None
            if command == 'q':
                return
            if mode == 'xiaozhi' and state == adf.AGENT_CONNECTED and (not opened or command == 'v'):
                agent.begin_voice('你好小智')
                opened = True
                print('Connected. Opening voice channel. Send v to reopen after disconnect')
            ready = mode == 'xiaozhi' and agent.is_listening()
            if ready and not listening:
                print('Listening. Speak now')
            listening = ready
            if state == adf.AGENT_READY:
                if command == 'c':
                    agent.cancel()
                elif command == 't' and mode == 'coze':
                    agent.send_text('Tell me a short joke')
                elif command == 's' and mode == 'vision':
                    agent.snap('What color is the card?')
                    print('Agent sent one JPEG')


if __name__ == '__main__':
    mode = globals().get('UPLOAD', '')
    xiaozhi = mode in ('xiaozhi', 'xiaozhi-mcp', 'xiaozhi-full', 'xiaozhi-full-mcp')
    if xiaozhi or mode in ('voice', 'vision', 'coze'):
        if not globals().get('SSID'):
            raise ValueError('Set SSID locally')
        with adf.Wifi() as wifi:
            wifi.connect(SSID, globals().get('PASSWORD', ''), 25)
            import ntptime
            ntptime.settime()
            if xiaozhi:
                session = adf.Agent.xiaozhi(lite=not mode.startswith('xiaozhi-full'), volume_tool=mode.endswith('-mcp'))
                mode = 'xiaozhi'
            elif mode == 'coze':
                session = adf.Agent.coze(globals().get('ACCESS_TOKEN'), globals().get('BOT_ID'), subtitles=True)
            else:
                session = adf.Agent(globals().get('API_KEY'), globals().get('WORKSPACE_ID'),
                                    globals().get('APP_ID'), vision=mode == 'vision')
            chat(session, mode)
        print('Agent closed')
    else:
        with adf.Agent('offline', 'offline', 'offline') as agent:
            print('Agent offline state', agent.state())
        print('Agent closed. No upload. Set UPLOAD to xiaozhi (Lite), xiaozhi-full (append -mcp for volume control), '
              'voice, vision or coze')
