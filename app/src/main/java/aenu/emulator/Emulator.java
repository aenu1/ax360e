// SPDX-License-Identifier: WTFPL
package aenu.emulator;

import android.os.Build;
import android.os.ParcelFileDescriptor;
import android.view.Surface;

import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;

public class Emulator {

    public static class ConfigFileException extends Exception{
    }

    public static class BootException extends Exception{
    }

    public static class Config{

        String config_path=null;
        private long n_handle;

        private native long native_open_config(String config_str) ;
        private native String native_close_config(long n_handle);
        private native long native_open_config_file(String config_path) ;
        private native String native_load_config_entry(long n_handle,String tag);

        private native String[] native_load_config_entry_ty_arr(long n_handle,String tag);
        private native void native_save_config_entry(long n_handle,String tag,String val);

        private native void native_save_config_entry_ty_arr(long n_handle,String tag,String[] val);

        private native int native_load_config_tab_arr_size(long n_handle, String tag);
        private native String native_load_config_tab_arr_entry(long n_handle, String tag, int index);
        private native void native_save_config_tab_arr_entry(long n_handle, String tag, int index, String val);

        private native void native_close_config_file(long n_handle,String config_path);
        public static Emulator.Config open_config_file(String config_path) throws Emulator.ConfigFileException
        {
            Emulator.Config config=new Emulator.Config();
            config.config_path=config_path;
            if((config.n_handle=config.native_open_config_file(config_path))==0)
                throw new Emulator.ConfigFileException();
            return config;
        }

        public static Emulator.Config open_config_from_string(String config_str) throws Emulator.ConfigFileException
        {
            Emulator.Config config=new Emulator.Config();
            if((config.n_handle=config.native_open_config(config_str))==0)
                throw new Emulator.ConfigFileException();
            return config;
        }

        public String load_config_entry(String tag)
        {
            return native_load_config_entry(n_handle,tag);
        }


        public String[] load_config_entry_ty_arr(String tag)
        {
            return native_load_config_entry_ty_arr(n_handle,tag);
        }
        public void save_config_entry(String tag,String val)
        {
            native_save_config_entry(n_handle,tag,val);
        }

        public void save_config_entry_ty_arr(String tag,String[] val)
        {
            native_save_config_entry_ty_arr(n_handle,tag,val);
        }

        public int load_config_tab_arr_size(String tag)
        {
            return native_load_config_tab_arr_size(n_handle, tag);
        }

        public String load_config_tab_arr_entry(String tag, int index)
        {
            return native_load_config_tab_arr_entry(n_handle, tag, index);
        }

        public void save_config_tab_arr_entry(String tag, int index, String val)
        {
            native_save_config_tab_arr_entry(n_handle, tag, index, val);
        }
        public void close_config_file()
        {
            if(config_path==null)
                throw new RuntimeException("should use method close_config");
            native_close_config_file(n_handle,config_path);
        }

        public String close_config()
        {
            if(config_path!=null)
                throw new RuntimeException("should use method close_config_file");
            return native_close_config(n_handle);
        }
    }

    public static class Path{
        String uri;
        int fd;
        public static Path from(String uri,int fd){
            Path p=new Path();
            p.uri=uri;
            p.fd=fd;
            return p;
        }
    }
    public boolean support_custom_driver(){
        try {
            // kgsl-3d0: Adreno; mali0: Mali(kbase内核驱动,panvk自定义驱动使用)
            return new File("/dev/kgsl-3d0").exists() || new File("/dev/mali0").exists();
        }catch(Exception e){
            return false;
        }
    }

    //adrenotools的功能(如自定义驱动强制最大频率)只在Adreno设备上有效
    public boolean is_adreno_device(){
        try {
            return new File("/dev/kgsl-3d0").exists();
        }catch(Exception e){
            return false;
        }
    }

    public native void setup_game_path(String path);
    public native void setup_game_path(Emulator.Path path);
    public native void setup_surface(Surface sf);
    public native void boot() throws Emulator.BootException;

    public native void key_event(int key_code,boolean pressed,int value);

    // Forward text from the Android soft keyboard to the emulator UI
    // (KeyboardInputDialog). done=true commits the text (acts like OK).
    public native void ime_input(String text,boolean done);

    public native void quit();

    public native boolean is_running();
    public native boolean is_paused();

    public native void pause();

    public native void resume();

    public native void change_surface(int w,int h);

    public native void surface_changed();

    // savestate: serialize/restore the whole emulator state to/from
    // the given file path. Blocking; call from a background thread.
    public native boolean save_state(String path);

    public native boolean load_state(String path);

    // savestate lifecycle phase: 0 idle, 1 pausing, 2 frozen,
    // 3 saving, 4 restoring, 5 resuming
    public native int state_phase();

}
