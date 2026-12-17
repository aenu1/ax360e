package aenu.ax360e;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.Dialog;
import android.content.Context;
import android.content.DialogInterface;
import android.content.Intent;
import android.content.SharedPreferences;
import android.net.Uri;
import android.os.Handler;
import android.os.Message;
import android.os.ParcelFileDescriptor;
import android.preference.PreferenceManager;
import android.text.Editable;
import android.text.InputType;
import android.text.TextWatcher;
import android.util.Log;
import android.util.SparseIntArray;
import android.view.InputDevice;
import android.view.InputEvent;
import android.view.KeyEvent;
import android.view.MotionEvent;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.view.ViewGroup;
import android.view.inputmethod.EditorInfo;
import android.view.inputmethod.InputMethodManager;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.TextView;
import android.widget.Toast;

import androidx.annotation.NonNull;
import androidx.documentfile.provider.DocumentFile;

import java.io.File;

// Created by aenu on 2025/7/29.
// SPDX-License-Identifier: WTFPL
public class EmulatorActivity extends Activity implements SurfaceHolder.Callback, View.OnGenericMotionListener {

    static final int DELAY_ON_CREATE=0xaeae0001;
    public static final String EXTRA_GAME_URI="game_uri";
    public static final String EXTRA_CONFIG_PATH="config_path";
    static SurfaceView sf=null;
    // Soft keyboard support for the ImGui keyboard input dialog.
    static EmulatorActivity g_activity=null;
    EditText soft_input_view=null;
    InputMethodManager imm=null;

    public static void show_soft_input(final String initial){
        final EmulatorActivity act=g_activity;
        if(act==null||act.soft_input_view==null) return;
        act.runOnUiThread(new Runnable(){
            @Override
            public void run(){
                act.soft_input_view.setText(initial==null?"":initial);
                act.soft_input_view.setSelection(act.soft_input_view.getText().length());
                act.soft_input_view.requestFocus();
                if(act.imm!=null)
                    act.imm.showSoftInput(act.soft_input_view,InputMethodManager.SHOW_IMPLICIT);
            }
        });
    }

    public static void hide_soft_input(){
        final EmulatorActivity act=g_activity;
        if(act==null||act.soft_input_view==null) return;
        act.runOnUiThread(new Runnable(){
            @Override
            public void run(){
                if(act.imm!=null)
                    act.imm.hideSoftInputFromWindow(act.soft_input_view.getWindowToken(),0);
                act.soft_input_view.clearFocus();
                // Give gamepad key events back to the emulator surface.
                if(sf!=null) sf.requestFocus();
            }
        });
    }

    //native(AndroidInputDriver::SetState)上报的游戏震动：左/右电机速度 0..65535。
    //只 post 到 UI 线程即返回，不阻塞 guest 线程
    public static void on_gamepad_rumble(final int left_motor_speed, final int right_motor_speed){
        Log.d("ax360e_rumble","L="+left_motor_speed+" R="+right_motor_speed);
        final EmulatorActivity act=g_activity;
        if(act==null) return;
        act.runOnUiThread(new Runnable(){
            @Override
            public void run(){
                RumbleManager.rumble(left_motor_speed,right_motor_speed);
            }
        });
    }

    void setup_soft_input(){
        g_activity=this;
        imm=(InputMethodManager)getSystemService(INPUT_METHOD_SERVICE);
        soft_input_view=new EditText(this);
        // Invisible 1x1 widget used only to host the IME connection.
        soft_input_view.setLayoutParams(new FrameLayout.LayoutParams(1,1));
        soft_input_view.setAlpha(0f);
        soft_input_view.setBackgroundColor(0);
        soft_input_view.setInputType(InputType.TYPE_CLASS_TEXT);
        soft_input_view.setImeOptions(EditorInfo.IME_ACTION_DONE);
        soft_input_view.addTextChangedListener(new TextWatcher(){
            @Override public void beforeTextChanged(CharSequence s,int a,int b,int c){}
            @Override public void onTextChanged(CharSequence s,int a,int b,int c){}
            @Override public void afterTextChanged(Editable s){
                // Live-sync the typed text into the ImGui dialog buffer.
                Emulator.get.ime_input(s.toString(),false);
            }
        });
        soft_input_view.setOnEditorActionListener(new TextView.OnEditorActionListener(){
            @Override
            public boolean onEditorAction(TextView v,int actionId,KeyEvent event){
                if(actionId==EditorInfo.IME_ACTION_DONE||actionId==EditorInfo.IME_NULL){
                    Emulator.get.ime_input(v.getText().toString(),true);
                    hide_soft_input();
                    return true;
                }
                return false;
            }
        });
        // After the IME has been dismissed (e.g. via back), hand mapped
        // gamepad keys back to the emulator instead of eating them here.
        soft_input_view.setOnKeyListener(new View.OnKeyListener(){
            @Override
            public boolean onKey(View v,int keyCode,KeyEvent event){
                if(imm!=null&&imm.isAcceptingText()) return false;
                int gameKey=keysMap.get(keyCode,KEY_NO_MAPPED);
                if(gameKey==KEY_NO_MAPPED) return false;
                if(event.getAction()==KeyEvent.ACTION_DOWN){
                    if(event.getRepeatCount()==0)
                        Emulator.get.key_event(gameKey,true,VirtualControl.KEY_VALUE_UNUSED);
                    if(sf!=null) sf.requestFocus();
                    return true;
                }else if(event.getAction()==KeyEvent.ACTION_UP){
                    Emulator.get.key_event(gameKey,false,VirtualControl.KEY_VALUE_UNUSED);
                    if(sf!=null) sf.requestFocus();
                    return true;
                }
                return false;
            }
        });
        ViewGroup root=(ViewGroup)sf.getParent();
        root.addView(soft_input_view);
    }
    private SparseIntArray keysMap = new SparseIntArray();
    boolean started=false;
    Dialog delay_dialog=null;
    String game_uri=null;
    final Handler delay_on_create=new Handler(new Handler.Callback(){
        @Override
        public boolean handleMessage(@NonNull Message msg) {

            if(msg.what!=DELAY_ON_CREATE) return false;
            if(delay_dialog!=null){
                delay_dialog.dismiss();
                delay_dialog=null;
            }
            on_create();
            return true;
        }
    });
    void on_create(){
        game_uri=getIntent().getStringExtra(EXTRA_GAME_URI);
        aenu.emulator.Emulator.Path path=aenu.emulator.Emulator.Path.from(game_uri,-1);
        String config_path=getIntent().getStringExtra(EXTRA_CONFIG_PATH);
        if(config_path==null) config_path=Application.get_global_config_file().getAbsolutePath();

        // 游戏文件已经不在了(游戏目录被改名/移动):不启动模拟器,直接提示。
        if(!game_file_exists(this,game_uri)){
            show_game_not_found_dialog();
            return;
        }

        Emulator.get.setup_context(this);
        Uri game_dir=MainActivity.load_pref_game_dir(this);
        if(game_dir!=null)
            Emulator.get.setup_document_file_tree(DocumentFile.fromTreeUri(this,game_dir));
        Emulator.get.setup_game_path(path);
        Emulator.get.setup_launch_args(new String[]{
                "--storage_root="+Application.get_xe_storage_root().getAbsolutePath(),
                "--config="+config_path,
                "--log_file="+Application.get_app_data_dir().getAbsolutePath()+"/xe.log",
                /*"--storage_root=/storage/emulated/0/Download/ax360e",
                "--log_file=/storage/emulated/0/Download/ax360e/xe.log",*/
        });
        setContentView(R.layout.activity_emulator);
        sf = (SurfaceView) findViewById(R.id.surface_view);
        sf.getHolder().addCallback(EmulatorActivity.this);

        sf.setFocusable(true);
        sf.setFocusableInTouchMode(true);
        sf.requestFocus();
        sf.setOnGenericMotionListener(this);

        setup_soft_input();

        load_key_map();
        //"手机模拟震动"开关存 SharedPreferences（xenia 启动会重写 toml 丢弃未知键，不能放配置文件）
        RumbleManager.init(this, PreferenceManager.getDefaultSharedPreferences(this)
                .getBoolean("phone_vibration",false));
    }
    void load_key_map() {
        final SharedPreferences sPrefs = PreferenceManager.getDefaultSharedPreferences(this);
        keysMap.clear();
        for (int i = 0; i < KeyMapConfig.KEY_NAMEIDS.length; i++) {
            String keyName = Integer.toString(KeyMapConfig.KEY_NAMEIDS[i]);
            int keyCode = sPrefs.getInt(keyName, KeyMapConfig.DEFAULT_KEYMAPPERS[i]);
            keysMap.put(keyCode, KeyMapConfig.KEY_VALUES[i]);
        }
    }
    // 游戏文档还在不在。只管 content:// 的 URI;没有 URI 或查不了时按"在"处理,
    // 交给 native 的 DocumentFile::find 兜底(它找不到会调 show_game_not_found)。
    // 用 fromSingleUri 按完整 URI 查:项目依赖的 documentfile 1.0.0 里 fromTreeUri 会丢掉
    // document 段、只指回游戏目录的根,只要目录还在就永远"存在"。
    static boolean game_file_exists(Context ctx, String uri_str){
        if(uri_str==null||uri_str.isEmpty()) return true;
        try{
            Uri uri=Uri.parse(uri_str);
            if(!"content".equals(uri.getScheme())) return true;
            DocumentFile doc=DocumentFile.fromSingleUri(ctx,uri);
            return doc==null||doc.exists();
        }catch(Throwable t){
            return true;
        }
    }

    // native 启动游戏时没找到文档(ax360e_emu.cpp)调进来,可能在模拟器线程上。
    public static void show_game_not_found(final String uri){
        Log.d("ax360e-launch","game not found: "+uri);
        final EmulatorActivity act=g_activity;
        if(act==null) return;
        act.runOnUiThread(new Runnable(){
            @Override
            public void run(){
                act.show_game_not_found_dialog();
            }
        });
    }

    boolean not_found_dialog_up=false;
    // 游戏找不到时的提示。重选目录要回主界面做(游戏列表的刷新在那里),所以带话回去。
    void show_game_not_found_dialog(){
        if(not_found_dialog_up||isFinishing()) return;
        not_found_dialog_up=true;
        MainActivity.show_game_dir_gone_dialog(this,new Runnable(){
            @Override
            public void run(){
                Intent intent=new Intent(EmulatorActivity.this,MainActivity.class);
                intent.addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP|Intent.FLAG_ACTIVITY_SINGLE_TOP);
                intent.putExtra(MainActivity.EXTRA_REQUEST_GAME_DIR,true);
                startActivity(intent);
                finish();
            }
        },new Runnable(){
            @Override
            public void run(){
                finish();
            }
        });
    }

    @Override
    protected void onCreate(android.os.Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        if(!Application.should_delay_load()){
            on_create();
            return;
        }

        delay_dialog=ProgressTask.create_progress_dialog( this,getString(R.string.loading));
        delay_dialog.show();
        new Thread() {
            @Override
            public void run() {
                try {
                    Thread.sleep(500);
                    Emulator.load_library();
                    Thread.sleep(100);
                    delay_on_create.sendEmptyMessage(DELAY_ON_CREATE);
                } catch (InterruptedException e) {
                    throw new RuntimeException(e);
                }
            }
        }.start();
        return;
    }

    @Override
    public void onBackPressed()
    {

        if(delay_dialog!=null||quitting)
            return;
        // A savestate save/load is in flight: the native lifecycle owns the
        // emulator and the progress dialog is not cancelable.
        if(ss_busy)
            return;

        // A managed dialog is up (possibly still mid-attach, before its
        // window could consume this BACK itself): close it. The dismiss
        // bookkeeping resumes the game.
        if(picker_dialog!=null){ close_picker(); return; }
        if(cheat_dialog!=null){ close_cheat_dialog(); return; }
        if(menu_dialog!=null){ close_menu(); return; }

        show_pause_menu();
    }

    // ============ pause ownership (XenDroid multi-owner pattern) ============
    // The game runs only while NO owner wants it paused. Owners:
    //   owner_menu      - in-game menu / slot picker up (dialog shown = paused)
    //   owner_background- activity stopped (onStop/onStart)
    //   owner_surface   - the render surface is gone; a separate owner from
    //                     owner_background because onStart can run BEFORE
    //                     surfaceCreated recreates the surface - resuming in
    //                     that gap wakes the CP into a destroyed swapchain
    //                     (observed wedge: vblank heartbeat never resumes)
    //   owner_focus     - window focus lost to ANY other window (our dialogs,
    //                     system prompts), debounced 250ms
    // sync_pause() converges the ASYNC native pause to the latest target,
    // so it is safe to call from any transition in any order; pause() while
    // already paused and resume() while running are no-ops.
    volatile boolean owner_menu=false;
    volatile boolean owner_background=false;
    volatile boolean owner_surface=false;
    volatile boolean owner_focus=false;
    // True while a native save/load runs: its settle logic unfreezes the
    // guest on its own, so the owner machine must not touch the emulator.
    volatile boolean ss_busy=false;
    // finish() was picked - stay paused through teardown, never auto-resume.
    volatile boolean quitting=false;

    final android.os.Handler pause_handler=new android.os.Handler();
    final Runnable focus_pause_run=new Runnable(){
        @Override
        public void run(){
            if(started&&!ss_busy&&!quitting){
                owner_focus=true;
                sync_pause();
            }
        }
    };

    static final String TAG_PAUSE="ax360e-pause";
    static final int FOCUS_PAUSE_DEBOUNCE_MS=250;

    void sync_pause(){
        if(!started||ss_busy) return;
        final boolean want_pause=owner_menu||owner_background||owner_surface
                ||owner_focus||quitting;
        android.util.Log.d(TAG_PAUSE,"owners menu="+owner_menu+" bg="+owner_background
                +" surface="+owner_surface+" focus="+owner_focus
                +" quitting="+quitting+" -> "
                +(want_pause?"PAUSE":"RESUME"));
        if(want_pause)
            Emulator.get.pause();
        else
            Emulator.get.resume();
    }

    // savestate: 5 slots (0-4) per game under
    // <app data>/savestate/slot<N>_<uri hash>.sav
    static final int SAVESTATE_SLOTS=5;
    // The top-level pause menu dialog.
    AlertDialog menu_dialog=null;
    // Non-null while the slot picker (second-level dialog) is up.
    AlertDialog picker_dialog=null;
    // Non-null while the cheats window (memory search / write / freeze) is up.
    // It owns the menu pause like the picker does.
    Dialog cheat_dialog=null;
    // Non-cancelable progress dialog shown while a save/load runs.
    android.app.ProgressDialog ss_progress=null;

    // Dialog.dismiss() on a dialog that was never attached (BACK raced the
    // show()) does NOT fire the dismiss listener, so the bookkeeping is run
    // manually in that case; the *_dismissed() methods are idempotent to
    // keep both paths safe.
    void close_menu(){
        if(menu_dialog==null) return;
        if(menu_dialog.isShowing()) menu_dialog.dismiss();
        else menu_dismissed();
    }

    void menu_dismissed(){
        if(menu_dialog==null) return;
        menu_dialog=null;
        // The slot picker / cheats window is taking over (or a delete-refresh
        // recreated it): the pause must survive the transition.
        if(picker_dialog==null&&cheat_dialog==null) owner_menu=false;
        sync_pause();
    }

    void show_cheat_dialog(){
        if(cheat_dialog!=null) return;
        // Called from the menu's item click: the menu is dismissed right
        // after this returns, and menu_dismissed() keeps the pause because
        // cheat_dialog is already set.
        owner_menu=true;
        sync_pause();
        final CheatDialog d=new CheatDialog(this);
        cheat_dialog=d;
        d.setOnDismissListener(new DialogInterface.OnDismissListener(){
            @Override
            public void onDismiss(DialogInterface p1){
                cheat_dismissed();
            }
        });
        d.show();
    }

    void close_cheat_dialog(){
        if(cheat_dialog==null) return;
        if(cheat_dialog.isShowing()) cheat_dialog.dismiss();
        else cheat_dismissed();
    }

    void cheat_dismissed(){
        if(cheat_dialog==null) return;
        cheat_dialog=null;
        owner_menu=false;
        sync_pause();
        // Give gamepad key events back to the emulator surface.
        if(sf!=null) sf.requestFocus();
    }

    void close_picker(){
        if(picker_dialog==null) return;
        if(picker_dialog.isShowing()) picker_dialog.dismiss();
        else picker_dismissed();
    }

    void picker_dismissed(){
        if(picker_dialog==null) return;
        picker_dialog=null;
        owner_menu=false;
        sync_pause();
    }

    void show_pause_menu(){
        if(ss_busy||quitting) return;
        if(!started) return;   // still booting - BACK is ignored (XenDroid)
        if(menu_dialog!=null) return;   // reentry guard
        owner_menu=true;
        sync_pause();

        AlertDialog.Builder ab=new AlertDialog.Builder(this);
        ab.setItems(new CharSequence[]{getString(R.string.save_state),getString(R.string.load_state),getString(R.string.cheat_menu),getString(R.string.quit)}, new DialogInterface.OnClickListener(){
            @Override
            public void onClick(DialogInterface p1, int which)
            {
                if(which==0||which==1){
                    show_slot_picker(which==0);
                }
                else if(which==2){
                    show_cheat_dialog();
                }
                else if(which==3){
                    quitting=true;
                    finish();
                }
                else{
                    close_menu();
                }
            }
        });
        AlertDialog d=ab.create();
        d.setOnDismissListener(new DialogInterface.OnDismissListener(){
            @Override
            public void onDismiss(DialogInterface p1)
            {
                menu_dismissed();
            }
        });
        menu_dialog=d;
        d.show();
    }

    String slot_desc(java.io.File f){
        if(!f.exists()) return String.format("<%s>",getString(R.string.empty));
        return new java.text.SimpleDateFormat("MM-dd HH:mm",java.util.Locale.US)
                .format(new java.util.Date(f.lastModified()))
                +String.format("  %.1fMB",f.length()/1048576.0);
    }

    void show_slot_picker(final boolean save){
        // The picker owns the menu pause itself (covers the delete-refresh
        // recreate too), so the menu->picker transition keeps the game
        // frozen even if the menu's dismiss bookkeeping runs first.
        owner_menu=true;
        sync_pause();
        final java.io.File[] files=new java.io.File[SAVESTATE_SLOTS];
        final CharSequence[] items=new CharSequence[SAVESTATE_SLOTS];
        for(int i=0;i<SAVESTATE_SLOTS;i++){
            files[i]=get_savestate_file(i);
            items[i]=getString(R.string.slot)+" "+i+"    "+slot_desc(files[i]);
        }

        AlertDialog.Builder ab=new AlertDialog.Builder(this);
        ab.setTitle(save?R.string.save_state:R.string.load_state);
        // ListView instead of setItems: long-press a slot to delete
        // its savestate (confirm dialog), tap to use it.
        android.widget.ListView lv=new android.widget.ListView(this);
        lv.setAdapter(new android.widget.ArrayAdapter<>(this,
                android.R.layout.simple_list_item_1,items));
        final android.app.Activity act=this;
        lv.setOnItemClickListener(new android.widget.AdapterView.OnItemClickListener(){
            @Override
            public void onItemClick(android.widget.AdapterView<?> p1,android.view.View p2,int which,long id)
            {
                ss_busy=true;
                // Dismiss without auto-resume: ss_busy suppresses sync_pause
                // until the operation finishes and converges itself.
                close_picker();
                start_savestate(save,which);
            }
        });
        lv.setOnItemLongClickListener(new android.widget.AdapterView.OnItemLongClickListener(){
            @Override
            public boolean onItemLongClick(android.widget.AdapterView<?> p1,android.view.View p2,final int which,long id)
            {
                final java.io.File f=files[which];
                if(!f.exists()) return true;
                new AlertDialog.Builder(act)
                    .setTitle(getString(R.string.delete_state))
                    .setMessage(getString(R.string.delete_state)+" "+f.getName()+"?")
                    .setPositiveButton(getString(android.R.string.ok),new DialogInterface.OnClickListener(){
                        @Override
                        public void onClick(DialogInterface d,int w){
                            f.delete();
                            java.io.File tmp=new java.io.File(f.getAbsolutePath()+".tmp");
                            if(tmp.exists()) tmp.delete();
                            // refresh the picker in place
                            close_picker();
                            //show_slot_picker(save);
                        }
                    })
                    .setNegativeButton(getString(android.R.string.cancel),null)
                    .show();
                return true;
            }
        });
        ab.setView(lv);
        AlertDialog d=ab.create();
        d.setOnDismissListener(new DialogInterface.OnDismissListener(){
            @Override
            public void onDismiss(DialogInterface p1)
            {
                picker_dismissed();
            }
        });
        picker_dialog=d;
        d.show();
    }

    // savestate slot file: <app data>/savestate/slot<N>_<uri hash>.sav
    public static java.io.File savestate_file_for(String uri,int slot){
        String key=uri!=null?uri:"default";
        java.io.File dir=new java.io.File(Application.get_app_data_dir(),"savestate");
        return new java.io.File(dir,"slot"+slot+"_"+Integer.toHexString(key.hashCode())+".sav");
    }

    java.io.File get_savestate_file(int slot){
        java.io.File dir=savestate_file_for(game_uri,slot).getParentFile();
        if(!dir.exists()) dir.mkdirs();
        return savestate_file_for(game_uri,slot);
    }

    void start_savestate(final boolean save, final int slot){
        final java.io.File f=get_savestate_file(slot);
        final android.app.Activity act=this;
        // Modal non-cancelable progress dialog while the savestate
        // runs: freeze + serialize can take seconds on big titles. The
        // native settle logic unfreezes the guest threads on its own (the
        // freeze needs them runnable), so ss_busy suppresses the whole owner
        // machine until the operation has finished.
        ss_progress=new android.app.ProgressDialog(act);
        ss_progress.setMessage(save?getString(R.string.saving):getString(R.string.loading));
        ss_progress.setCancelable(false);
        ss_progress.show();
        // Stage text poller (own thread): reads the native lifecycle
        // phase (1 pausing / 2 frozen / 3 saving / 4 restoring / 5 resuming)
        // and mirrors it in the dialog. Exits when the operation finishes.
        new Thread(new Runnable(){
            @Override
            public void run(){
                while(ss_busy){
                    final int ph=Emulator.get.state_phase();
                    final String msg;
                    if(ph==1) msg=getString(R.string.pausing);
                    else if(ph==2) msg=getString(R.string.frozen);
                    else if(ph==3) msg=getString(R.string.saving);
                    else if(ph==4) msg=getString(R.string.loading);
                    else if(ph==5) msg=getString(R.string.resuming);
                    else msg=save?getString(R.string.saving):getString(R.string.loading);
                    runOnUiThread(new Runnable(){
                        @Override
                        public void run(){
                            try{ if(ss_progress!=null) ss_progress.setMessage(msg); }catch(Throwable t){}
                        }
                    });
                    try{ Thread.sleep(400); }catch(InterruptedException e){ break; }
                }
            }
        }).start();
        // Operation worker (separate thread).
        new Thread(new Runnable(){
            @Override
            public void run(){
                final boolean ok;
                if(save) ok=Emulator.get.save_state(f.getAbsolutePath());
                else ok=Emulator.get.load_state(f.getAbsolutePath());
                runOnUiThread(new Runnable(){
                    @Override
                    public void run(){
                        if(ss_progress!=null){
                            try{ ss_progress.dismiss(); }catch(Throwable t){}
                            ss_progress=null;
                        }
                        ss_busy=false;
                        android.util.Log.d(TAG_PAUSE,"savestate done ok="+ok);
                        // Converge to whatever the owners now imply: resume in
                        // the foreground, stay paused if backgrounded meanwhile.
                        sync_pause();
                        if(ok)
                            android.widget.Toast.makeText(act,
                                    (save?getString(R.string.save_state):getString(R.string.load_state))+": "+("<"+getString(R.string.slot)+" "+slot+"> "+f.getName()),
                                    android.widget.Toast.LENGTH_LONG).show();
                        else
                            android.widget.Toast.makeText(act,
                                    getString(R.string.failed),
                                    android.widget.Toast.LENGTH_LONG).show();

                    }
                });
            }
        }).start();
    }

    @Override
    protected void onStart()
    {
        super.onStart();
        android.util.Log.d(TAG_PAUSE,"activity start");
        // Mirror of onStop: the lifecycle owner clears here, but the SURFACE
        // owner keeps the pause until surfaceCreated - never resume into a
        // swapchain that does not exist yet, and never run the game behind
        // an open menu.
        owner_background=false;
        sync_pause();
    }

    @Override
    protected void onStop()
    {
        super.onStop();
        android.util.Log.d(TAG_PAUSE,"activity stop");
        // Park the audio/GPU workers when the activity leaves the screen
        // (home / app switch / screen off) - audio must not keep playing in
        // the background.
        owner_background=true;
        sync_pause();
    }

    @Override
    public void onWindowFocusChanged(boolean hasFocus)
    {
        super.onWindowFocusChanged(hasFocus);
        if(hasFocus){
            android.util.Log.d(TAG_PAUSE,"focus gained");
            // Focus back: cancel any pending focus-pause and resume if the
            // focus loss was the only pause owner.
            pause_handler.removeCallbacks(focus_pause_run);
            if(owner_focus){
                owner_focus=false;
                sync_pause();
            }
        }else if(started){
            android.util.Log.d(TAG_PAUSE,"focus lost");
            // Any window on top of ours (a dialog - ours or the system's -
            // an IME-adjacent overlay, system prompts) takes the focus away.
            // Debounce transient losses, then pause: this is what makes
            // "a dialog is shown -> game paused, dialog hidden -> resumed"
            // hold for EVERY dialog, not just the managed ones.
            pause_handler.removeCallbacks(focus_pause_run);
            pause_handler.postDelayed(focus_pause_run,FOCUS_PAUSE_DEBOUNCE_MS);
        }
    }

    @Override
    protected void onDestroy()
    {
        super.onDestroy();
        RumbleManager.stop();
        if(g_activity==this) g_activity=null;
        System.exit(0);
    }

    final int KEY_NO_MAPPED = -1;

    @Override
    public boolean onKeyDown(int keyCode, KeyEvent event) {
        int gameKey = keysMap.get(keyCode, KEY_NO_MAPPED);
        if (gameKey == KEY_NO_MAPPED) return super.onKeyDown(keyCode, event);
        if (event.getRepeatCount() == 0){
            Emulator.get.key_event(gameKey, true,VirtualControl.KEY_VALUE_UNUSED);
            return true;
        }
        return super.onKeyDown(keyCode, event);
    }

    @Override
    public boolean onKeyUp(int keyCode, KeyEvent event) {
        int gameKey = keysMap.get(keyCode, KEY_NO_MAPPED);
        if (gameKey != KEY_NO_MAPPED) {
            Emulator.get.key_event(gameKey, false,VirtualControl.KEY_VALUE_UNUSED);
            return true;
        }
        return super.onKeyUp(keyCode, event);
    }
    @Override
    public void surfaceCreated(@NonNull SurfaceHolder holder) {

        if(!started){
            started=true;
            owner_surface=false;

            Emulator.get.setup_surface(holder.getSurface());
            try {
                Emulator.get.boot();
            } catch (aenu.emulator.Emulator.BootException e) {
                throw new RuntimeException(e);
            }
        }
        else{
            android.util.Log.d(TAG_PAUSE,"surface created (reattach)");
            Emulator.get.setup_surface(holder.getSurface());
            Emulator.get.surface_changed();
            // Surface is back (return from background / surface recreate):
            // resume only if no dialog owns the pause - never run the game
            // behind an open menu. This is the earliest SAFE resume point:
            // the swapchain target exists again.
            owner_surface=false;
            sync_pause();
        }

    }

    @Override
    public void surfaceChanged(@NonNull SurfaceHolder holder, int format, int width, int height) {
        if(!started) return;
        if(width==0||height==0) return;
        Emulator.get.change_surface(width,height);
    }

    @Override
    public void surfaceDestroyed(@NonNull SurfaceHolder holder) {
        if(!started) return;
        android.util.Log.d(TAG_PAUSE,"surface destroyed");
        // Park the pipeline BEFORE the surface teardown so nothing presents
        // into a released window. owner_surface (not owner_background): it
        // must survive until surfaceCreated - onStart alone must not resume
        // into a dead swapchain.
        owner_surface=true;
        sync_pause();
        Emulator.get.setup_surface(null);
    }


    boolean handle_dpad(InputEvent event) {

        boolean pressed=false;
        if (event instanceof MotionEvent) {

            // Use the hat axis value to find the D-pad direction
            MotionEvent motionEvent = (MotionEvent) event;
            float xaxis = motionEvent.getAxisValue(MotionEvent.AXIS_HAT_X);
            float yaxis = motionEvent.getAxisValue(MotionEvent.AXIS_HAT_Y);

            // Check if the AXIS_HAT_X value is -1 or 1, and set the D-pad
            // LEFT and RIGHT direction accordingly.
            if (Float.compare(xaxis, -1.0f) == 0) {
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_LEFT, true,VirtualControl.KEY_VALUE_UNUSED);
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_RIGHT, false,VirtualControl.KEY_VALUE_UNUSED);
                pressed=true;
            } else if (Float.compare(xaxis, 1.0f) == 0) {
                Emulator.get.key_event( VirtualControl.KEY_CODE_DPAD_RIGHT, true,VirtualControl.KEY_VALUE_UNUSED);
                Emulator.get.key_event( VirtualControl.KEY_CODE_DPAD_LEFT, false,VirtualControl.KEY_VALUE_UNUSED);

                pressed=true;
            }
            // Check if the AXIS_HAT_Y value is -1 or 1, and set the D-pad
            // UP and DOWN direction accordingly.
            if (Float.compare(yaxis, -1.0f) == 0) {
                Emulator.get.key_event(  VirtualControl.KEY_CODE_DPAD_UP, true,VirtualControl.KEY_VALUE_UNUSED);
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_DOWN, false,VirtualControl.KEY_VALUE_UNUSED);

                pressed=true;
            } else if (Float.compare(yaxis, 1.0f) == 0) {
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_DOWN, true,VirtualControl.KEY_VALUE_UNUSED);
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_UP, false,VirtualControl.KEY_VALUE_UNUSED);

                pressed=true;
            }
        }
        else if (event instanceof KeyEvent) {

            // Use the key code to find the D-pad direction.
            KeyEvent keyEvent = (KeyEvent) event;
            if (keyEvent.getKeyCode() == KeyEvent.KEYCODE_DPAD_LEFT) {
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_LEFT, true,VirtualControl.KEY_VALUE_UNUSED);
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_RIGHT, false,VirtualControl.KEY_VALUE_UNUSED);

                pressed=true;

            } else if (keyEvent.getKeyCode() == KeyEvent.KEYCODE_DPAD_RIGHT) {
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_RIGHT, true,VirtualControl.KEY_VALUE_UNUSED);
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_LEFT, false,VirtualControl.KEY_VALUE_UNUSED);

                pressed=true;

            } else if (keyEvent.getKeyCode() == KeyEvent.KEYCODE_DPAD_UP) {
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_UP, true,VirtualControl.KEY_VALUE_UNUSED);
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_DOWN, false,VirtualControl.KEY_VALUE_UNUSED);

                pressed=true;

            } else if (keyEvent.getKeyCode() == KeyEvent.KEYCODE_DPAD_DOWN) {
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_DOWN, true,VirtualControl.KEY_VALUE_UNUSED);
                Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_UP, false,VirtualControl.KEY_VALUE_UNUSED);

                pressed=true;

            }
        }

        if(pressed) return true;
        Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_LEFT, false,VirtualControl.KEY_VALUE_UNUSED);
        Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_UP, false,VirtualControl.KEY_VALUE_UNUSED);
        Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_RIGHT, false,VirtualControl.KEY_VALUE_UNUSED);
        Emulator.get.key_event(VirtualControl.KEY_CODE_DPAD_DOWN, false,VirtualControl.KEY_VALUE_UNUSED);
        return false;
    }


    private static boolean isDpadDevice(MotionEvent event) {
        // Check that input comes from a device with directional pads.
        if ((event.getSource() & InputDevice.SOURCE_DPAD)
                != InputDevice.SOURCE_DPAD) {
            return true;
        } else {
            return false;
        }
    }

    @Override
    public boolean onGenericMotion(View v, MotionEvent event) {

        if(isDpadDevice(event)&& handle_dpad(event)) return true;

        if ((event.getSource() & InputDevice.SOURCE_JOYSTICK) == InputDevice.SOURCE_JOYSTICK/*&&
			event.getAction() == MotionEvent.ACTION_MOVE*/) {
            float laxisX = event.getAxisValue(MotionEvent.AXIS_X);
            float laxisY = event.getAxisValue(MotionEvent.AXIS_Y);
            float raxisX = event.getAxisValue(MotionEvent.AXIS_Z);
            float raxisY = event.getAxisValue(MotionEvent.AXIS_RZ);

            final short _0=0;

            //左摇杆
            {
                if(laxisX!=0){
                    if(laxisX<0){
                        Emulator.get.key_event(VirtualControl.KEY_CODE_LTHUMB_RIGHT,false,_0);
                        Emulator.get.key_event(VirtualControl.KEY_CODE_LTHUMB_LEFT,true,(short) (laxisX*32768.0f));
                    }
                    else{
                        Emulator.get.key_event(VirtualControl.KEY_CODE_LTHUMB_LEFT,false,_0);
                        Emulator.get.key_event(VirtualControl.KEY_CODE_LTHUMB_RIGHT,true,(short)(Math.abs(laxisX)*32767.0f));
                    }
                }
                else{
                    Emulator.get.key_event(VirtualControl.KEY_CODE_LTHUMB_RIGHT,false,_0);
                    Emulator.get.key_event(VirtualControl.KEY_CODE_LTHUMB_LEFT,false,_0);
                }

                //Joystick 左上角为-1.0,-1.0
                //X360左下角为 -32768,-32768
                if(laxisY!=0){
                    if(laxisY<0){
                        Emulator.get.key_event(VirtualControl.KEY_CODE_LTHUMB_DOWN,false,_0);
                        Emulator.get.key_event(VirtualControl.KEY_CODE_LTHUMB_UP,true,(short)(-laxisY*32767.0f));
                    }else{
                        Emulator.get.key_event(VirtualControl.KEY_CODE_LTHUMB_UP,false,_0);
                        Emulator.get.key_event(VirtualControl.KEY_CODE_LTHUMB_DOWN,true,(short)(-laxisY*32768.0f));
                    }
                }
                else{
                    Emulator.get.key_event(VirtualControl.KEY_CODE_LTHUMB_DOWN,false,_0);
                    Emulator.get.key_event(VirtualControl.KEY_CODE_LTHUMB_UP,false,_0);
                }
            }
            //右摇杆
            {
                if(raxisX!=0){
                    if(raxisX<0){
                        Emulator.get.key_event(VirtualControl.KEY_CODE_RTHUMB_RIGHT,false,_0);
                        Emulator.get.key_event(VirtualControl.KEY_CODE_RTHUMB_LEFT,true,(short)(raxisX*32768.f));
                    }else{
                        Emulator.get.key_event(VirtualControl.KEY_CODE_RTHUMB_LEFT,false,_0);
                        Emulator.get.key_event(VirtualControl.KEY_CODE_RTHUMB_RIGHT,true,(short)(raxisX*32767.0f));
                    }
                }
                else{
                    Emulator.get.key_event(VirtualControl.KEY_CODE_RTHUMB_RIGHT,false,_0);
                    Emulator.get.key_event(VirtualControl.KEY_CODE_RTHUMB_LEFT,false,_0);
                }

                //Joystick 左上角为-1.0,-1.0
                //X360左下角为 -32768,-32768
                if(raxisY!=0){
                    if(raxisY<0){
                        Emulator.get.key_event(VirtualControl.KEY_CODE_RTHUMB_DOWN,false,_0);
                        Emulator.get.key_event(VirtualControl.KEY_CODE_RTHUMB_UP,true,(short)(-raxisY*32767.0f));
                    }else{
                        Emulator.get.key_event(VirtualControl.KEY_CODE_RTHUMB_UP,false,_0);
                        Emulator.get.key_event(VirtualControl.KEY_CODE_RTHUMB_DOWN,true,(short)(-raxisY*32768.0f));
                    }
                }
                else{
                    Emulator.get.key_event(VirtualControl.KEY_CODE_RTHUMB_DOWN,false,_0);
                    Emulator.get.key_event(VirtualControl.KEY_CODE_RTHUMB_UP,false,_0);
                }
            }
            return true;
        }

        return super.onGenericMotionEvent(event);
    }

}
