#!/usr/bin/env python3
"""Talk to the AICW Stick console over USB serial (macOS / Linux / Windows).

  stick.py status                 -> @aicw_status
  stick.py wifi                   -> asks SSID + password (hidden), sends >wifi=, then status
  stick.py host relay:<hostId>    -> >aicw_host=
  stick.py log [seconds]          -> raw boot / runtime log
  stick.py llm                    -> LLM Direct: asks URL, model, API key (hidden), turns it on
  stick.py llm status             -> @llm_status (also prints the web page address)
  stick.py llm set <field> <val>  -> >llm_<field>=<val>  (model, url, prov, stt_model, tts_model...)
  stick.py chat <text>            -> one typed chat turn, prints Dou's reply
  stick.py telegram               -> asks the bot token (hidden); the first person to message the bot owns it
"""
import getpass, glob, sys, time
import serial

def port():
    p = sorted(glob.glob("/dev/cu.usbmodem*")) or ["COM6"]
    return p[0]

def talk(cmds, wait=6, want=None):
    s = serial.Serial(port(), 115200, timeout=0.3)
    out = b""
    for c in cmds:
        s.write(b"\n" + c.encode() + b"\n")
        time.sleep(0.4)
    t = time.time()
    while time.time() - t < wait:
        out += s.read(4096)
        if want and all(w.encode() in out for w in want):
            break
    s.close()
    return out.decode("utf8", "replace")

def lines(txt, keys):
    return [l for l in txt.splitlines() if any(k in l for k in keys)]

a = sys.argv[1:] or ["status"]
if a[0] == "status":
    print("\n".join(lines(talk([">aicw_status"], 6, ["@aicw_status"]), ["@aicw"])) or "NO REPLY")
elif a[0] == "wifi":
    ssid = input("Ten Wi-Fi (SSID): ").strip()
    pw = getpass.getpass("Mat khau (an): ")
    r = talk([f">wifi={ssid}\t{pw}"], 20, ["@wifi"])
    print("\n".join(lines(r, ["@wifi"])) or "KHONG THAY @wifi")
    time.sleep(8)
    print("\n".join(lines(talk([">aicw_status"], 8, ["@aicw_status"]), ["@aicw"])) or "KHONG THAY @aicw_status")
elif a[0] == "host":
    print("\n".join(lines(talk([">aicw_host=" + a[1]], 6, ["@aicw_host"]), ["@aicw"])) or "NO REPLY")
elif a[0] == "llm":
    if len(a) > 1 and a[1] == "status":
        print("\n".join(lines(talk([">llm_status"], 6, ["@llm_status"]), ["@llm_status"])) or "NO REPLY")
    elif len(a) > 3 and a[1] == "set":
        print("\n".join(lines(talk([f">llm_{a[2]}={' '.join(a[3:])}"], 6, ["@llm "]), ["@llm"])) or "NO REPLY")
    else:
        url = input("Base URL [https://api.openai.com/v1]: ").strip() or "https://api.openai.com/v1"
        prov = "anthropic" if "anthropic" in url else "openai"
        model = input("Model [gpt-4o-mini]: ").strip() or "gpt-4o-mini"
        key = getpass.getpass("API key (an): ").strip()
        cmds = [f">llm_prov={prov}", f">llm_url={url}", f">llm_model={model}"]
        if "generativelanguage" in url:   # Gemini: listen + speak with the same key
            cmds += [f">llm_stt_model={model}", ">llm_tts_model=gemini-3.8-flash-tts", ">llm_tts_voice=Kore"]
        if key: cmds.append(f">llm_key={key}")
        cmds.append(">aicw_host=llm")
        r = talk(cmds, 8, ["@aicw_host"])
        print("\n".join(lines(r, ["@llm", "@aicw_host"])) or "NO REPLY")
        print("\n".join(lines(talk([">llm_status"], 6, ["@llm_status"]), ["@llm_status"])))
elif a[0] == "telegram":
    tok = getpass.getpass("Telegram bot token tu @BotFather (an): ").strip()
    print("\n".join(lines(talk([f">llm_tg_token={tok}"], 6, ["@llm "]), ["@llm"])) or "NO REPLY")
    print("Nhan mot tin bat ky cho bot: nguoi nhan dau tien se thanh chu cua Dou.")
elif a[0] == "chat":
    r = talk([">chat=" + " ".join(a[1:])], 60, ['"type":"done"'])
    print("\n".join(lines(r, ["@chat"])) or "NO REPLY")
elif a[0] == "log":
    secs = float(a[1]) if len(a) > 1 else 20
    s = serial.Serial(port(), 115200, timeout=0.3)
    t = time.time()
    while time.time() - t < secs:
        b = s.read(4096)
        if b:
            sys.stdout.write(b.decode("utf8", "replace")); sys.stdout.flush()
