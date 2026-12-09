"""Click an authored command board inside an actual Microsoft WebView2 renderer."""
import ctypes as C
from ctypes import wintypes as W
import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

import psutil

from fixture_input import absolute_game_pointer, key_state, mouse_transition, picture_point, point_window, window_class
from fixture_touch import gesture, start_touch
from isolated_player_probe import close_window, enum_type, focus_fixture, presentation, registered_location, start_foreground_fixture, start_player
from run_fixture import PROJECT_ROOT, bind, find_window, foreground_window, get_property, is_visible, output_geometry, set_thread_dpi, wait_for, window_pid
from uu_aligned_probe import bounds, native_cursor, pixel_client


def build():
    source=PROJECT_ROOT/'tools/fixtures/webview2'
    sdk=PROJECT_ROOT/'work/nuget-global/microsoft.web.webview2/1.0.4258.31'
    work=PROJECT_ROOT/'work/fixtures/webview2-command-bin'
    work.mkdir(exist_ok=True)
    compiler=Path(r'C:/Windows/Microsoft.NET/Framework64/v4.0.30319/csc.exe')
    args=[str(compiler),'/nologo','/target:winexe','/platform:x64','/out:CommandGame.exe',
          '/reference:System.Drawing.dll','/reference:System.Windows.Forms.dll']
    for name in ('Core','WinForms'):
        dll='Microsoft.Web.WebView2.'+name+'.dll'
        shutil.copyfile(sdk/'lib/net462'/dll,work/dll)
        args.append('/reference:'+dll)
    shutil.copyfile(sdk/'build/native/x64/WebView2Loader.dll',work/'WebView2Loader.dll')
    subprocess.run([*args,str(source/'CommandGame.cs')],cwd=work,check=True)
    return work/'CommandGame.exe',source/'commands.html'


def entries(file):
    if not file.exists(): return []
    return [json.loads(row) for row in file.read_text(encoding='utf-8-sig').splitlines() if row.endswith('}')]


def hierarchy(hwnd):
    result=[]
    @enum_type
    def child(window,_):
        name=C.create_unicode_buffer(120)
        window_class(window,name,len(name))
        parent=bind('GetAncestor',W.HWND,W.HWND,W.UINT)(window,1)
        result.append(dict(hwnd=window,parent=parent,cls=name.value,pid=window_pid(window),visible=bool(is_visible(window)),client=list(pixel_client(window))))
        return True
    bind('EnumChildWindows',W.BOOL,W.HWND,enum_type,W.LPARAM)(hwnd,child,0)
    return result


def exercise(folder,report):
    exe,html=build()
    ui,home,worker,panel=start_player(registered_location())
    game=None
    source=0
    restore=native_cursor()
    touched=[]
    try:
        game=psutil.Popen([str(exe),str(folder),str(html)],cwd=folder)
        source=wait_for(lambda: (w if (w:=find_window(None,'VN WebView2 Command Game')) and window_pid(w)==game.pid else 0),
                        'original WebView2 host',5)
        focus_fixture(game,source)
        scene=folder/'scene.jsonl'
        def ready():
            if (folder/'startup-error.txt').exists(): raise RuntimeError((folder/'startup-error.txt').read_text())
            return next((r for r in reversed(entries(scene)) if r['event']=='layout' and r['width']>100),None)
        layout=wait_for(ready,'rendered WebView2 command board',10)
        children=hierarchy(source)
        leaves=[item for item in children if item['visible'] and item['cls']=='Chrome_RenderWidgetHostHWND']
        report.update(game_pid=game.pid,host_frame=list(bounds(source)),host_client=list(pixel_client(source)),
                      layout=layout,children=children,exe_sha256=hashlib.sha256(exe.read_bytes()).hexdigest())
        if len(leaves)!=1: raise RuntimeError("Expected one live Chromium drawing HWND")
        buttons=[item for item in children if item['visible'] and item['pid']==game.pid and 'BUTTON.' in item['cls'].upper()]
        if len(buttons)!=1: raise RuntimeError("Expected a native HUD above the browser")
        button=buttons[0]
        drawing=leaves[0]['client']
        l,t,r,b=drawing
        if max(abs((r-l)-layout['width']*layout['dpi']),abs((b-t)-layout['height']*layout['dpi']))>2:
            raise RuntimeError("The independently measured CSS and native game extents disagree")
        for phase in ('original','enlarged'):
            if phase=='enlarged':
                start_foreground_fixture(ui,home,panel,game,source)
                output=wait_for(lambda: presentation(worker,source,(1,)),'enlarged WebView2 game',7)
                if not get_property(output,'VN.ProjectedInput'): raise RuntimeError("Missing projected input")
                crop=[C.c_ssize_t(get_property(output,'Magpie.Src'+side) or 0).value for side in ('Left','Top','Right','Bottom')]
                picture=output_geometry(output)
                report.update(captured=crop,picture=picture,header_excluded=crop==drawing)
            else:
                output=None
                crop=picture=drawing
            actions=report[phase]=[]
            for index in (0,4,8):
                css=layout['targets'][index]
                native=(l+round(css[0]*layout['dpi']),t+round(css[1]*layout['dpi']))
                screen=picture_point((native[0]-crop[0],native[1]-crop[1]),(crop[2]-crop[0],crop[3]-crop[1]),picture)
                base=len(entries(scene))
                absolute_game_pointer(source,*screen,surface=output,flags=2)
                try: time.sleep(.035)
                finally:
                    if foreground_window()==source: mouse_transition(4)
                touched.extend([list(screen),list(native)])
                result=wait_for(lambda: clicked(scene,base),f"actual browser click on command {index+1}",1.8)
                actions.append(dict(command=index+1,events=result,expected_css=css,picture_point=screen,
                                    receiving_window=point_window(W.POINT(*screen))))
                if ([e['event'] for e in result]!=['pointerdown','pointerup','click'] or
                        any(e['id']!=index+1 or max(abs(e['x']-css[0]),abs(e['y']-css[1]))>1.1 for e in result)):
                    raise AssertionError("A command selected the wrong DOM target or CSS coordinates")
                wait_for(lambda: native_cursor()==list(screen),"desktop pointer back on its command",1)
            bx,by,br,bb=button['client']
            local=((br-bx)//2,(bb-by)//2)
            native=(bx+local[0],by+local[1])
            screen=picture_point((native[0]-crop[0],native[1]-crop[1]),(crop[2]-crop[0],crop[3]-crop[1]),picture)
            if not output and point_window(W.POINT(*native))!=button['hwnd']: raise RuntimeError("HUD is covered by a different window")
            base=len(entries(scene))
            absolute_game_pointer(source,*screen,surface=output,flags=2)
            try: time.sleep(.045)
            finally:
                if foreground_window()==source: mouse_transition(4)
            touched.extend([list(screen),list(native)])
            def native_clicked():
                events=[e for e in entries(scene)[base:] if e['event']!='layout']
                return events if len(events)>=3 else None
            received=wait_for(native_clicked,f"{phase} native HUD command",1.5)
            report[phase+'_native_hud']=dict(hwnd=button['hwnd'],point=screen,local=local,events=received)
            if (sorted(e['event'] for e in received)!=['native-click','native-down','native-up'] or
                    any(max(abs(e['x']-local[0]),abs(e['y']-local[1]))>1 for e in received)):
                raise AssertionError("A native HUD event was lost or went through to the underlying browser")
            wait_for(lambda: native_cursor()==list(screen),"desktop pointer on its HUD command",1)
            if output:
                # Change only this private fixture. Reverse the stacking at identical
                # coordinates while the user is holding a mouse or touch contact.
                show=bind('ShowWindow',W.BOOL,W.HWND,C.c_int)
                def visible(value):
                    if window_pid(button['hwnd'])!=game.pid: raise RuntimeError("HUD lifetime changed")
                    show(button['hwnd'],8 if value else 0)
                    wait_for(lambda: bool(is_visible(button['hwnd']))==value,'fixture HUD state',1)
                start_touch()
                checks=[]
                for touch,hiding in ((False,True),(False,False),(True,True),(True,False)):
                    visible(hiding)
                    base=len(entries(scene))
                    if touch:
                        gesture(source,output,[[screen]],after_down=lambda: visible(not hiding))
                    else:
                        absolute_game_pointer(source,*screen,surface=output,flags=2)
                        try:
                            time.sleep(.04)
                            visible(not hiding)
                        finally:
                            if foreground_window()==source: mouse_transition(4)
                    time.sleep(.14)
                    events=[e for e in entries(scene)[base:] if e['event']!='layout']
                    checks.append(dict(touch=touch,hiding=hiding,events=events))
                    report['changing_native_hud']=checks
                    if events: raise AssertionError("A held contact selected a newly exposed game command")
                visible(True)
            if list(bounds(source))!=report['host_frame'] or foreground_window()!=source: raise AssertionError("Host moved or lost focus")
        if not report['header_excluded']: raise AssertionError("The embedded game still includes the host's custom heading")
    finally:
        if source and foreground_window()==source and native_cursor() in touched:
            if key_state(1)<0: mouse_transition(4)
            C.windll.user32.SetCursorPos(*restore)
        if game and game.is_running():
            if source: close_window(game,source)
            else: game.terminate()
        if ui.is_running(): close_window(ui,home)


def clicked(scene,base):
    data=[e for e in entries(scene)[base:] if e['event']!='layout']
    return data if any(e['event']=='click' for e in data) else None


if __name__=='__main__':
    set_thread_dpi(-4)
    if any(key_state(k)<0 for k in (1,2,4,5,6,16,17,18)): raise SystemExit("A button or modifier is held")
    folder=Path(tempfile.mkdtemp(prefix='registered-webview2-',dir=PROJECT_ROOT/'work/fixtures'))
    report={'status':'failed'}
    try:
        exercise(folder,report)
        report['status']='pass'
    except Exception as exc:
        report['error']=str(exc)
    (folder/'result.json').write_text(json.dumps(report,indent=2),encoding='utf8')
    print(folder,report.get('error',report['status']),flush=True)
    raise SystemExit(report['status']!='pass')
