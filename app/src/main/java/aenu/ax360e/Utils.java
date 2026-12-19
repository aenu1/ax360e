// SPDX-License-Identifier: WTFPL
package aenu.ax360e;

import android.app.Activity;
import android.content.Context;
import android.content.res.Configuration;
import android.content.res.AssetManager;
import android.database.Cursor;
import android.graphics.Bitmap;
import android.net.Uri;
import android.os.ParcelFileDescriptor;
import android.provider.DocumentsContract;
import android.view.Window;
import android.view.WindowManager;
import android.widget.Toast;

import androidx.core.view.WindowCompat;
import androidx.core.view.WindowInsetsCompat;
import androidx.core.view.WindowInsetsControllerCompat;

import org.json.JSONObject;

import java.io.ByteArrayOutputStream;
import java.io.File;
import java.io.FileInputStream;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.InputStream;
import java.util.HashMap;
import java.util.Map;
import java.util.zip.ZipEntry;
import java.util.zip.ZipInputStream;

public class Utils {
    /*
     * targetSdk>=35 强制边到边(edge-to-edge)显示,状态栏/导航栏透明,
     * 必须显式设置系统栏图标颜色,否则图标可能与窗口背景同色而不可见:
     * 亮色主题(白色背景) -> 深色图标;暗色主题(深色背景) -> 浅色图标。
     */
    public static void setup_system_bars_appearance(Activity a){
        Window w=a.getWindow();
        WindowInsetsControllerCompat wic=WindowCompat.getInsetsController(w,w.getDecorView());
        boolean is_night=(a.getResources().getConfiguration().uiMode
                &Configuration.UI_MODE_NIGHT_MASK)==Configuration.UI_MODE_NIGHT_YES;
        wic.setAppearanceLightStatusBars(!is_night);
        wic.setAppearanceLightNavigationBars(!is_night);
    }

    public static void enable_fullscreen(Window w){
        WindowCompat.setDecorFitsSystemWindows(w,false);
        WindowInsetsControllerCompat wic=WindowCompat.getInsetsController(w,w.getDecorView());
        wic.hide(WindowInsetsCompat.Type.systemBars());
        wic.setSystemBarsBehavior(WindowInsetsControllerCompat.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE);
        WindowManager.LayoutParams lp=w.getAttributes();
        lp.layoutInDisplayCutoutMode=WindowManager.LayoutParams.LAYOUT_IN_DISPLAY_CUTOUT_MODE_SHORT_EDGES;
        w.setAttributes(lp);
    }
    static String getFileNameFromUri(Uri uri) {
        String fileName = null;
        Cursor cursor = Application.ctx.getContentResolver().query(
                uri,
                new String[]{DocumentsContract.Document.COLUMN_DISPLAY_NAME},
                null, null, null
        );
        if (cursor != null) {
            if (cursor.moveToFirst()) {
                fileName = cursor.getString(cursor.getColumnIndexOrThrow(
                        DocumentsContract.Document.COLUMN_DISPLAY_NAME
                ));
            }
            cursor.close();
        }
        return fileName;
    }

    static void save_string(File file, String str){
        try{
            FileOutputStream fos=new FileOutputStream(file);
            fos.write(str.getBytes());
            fos.close();
        }catch(Exception e){
            e.printStackTrace();
        }
    }

    static String load_string(File file){
        try{
            FileInputStream fis=new FileInputStream(file);
            byte[] buf=new byte[fis.available()];
            fis.read(buf);
            fis.close();
            return new String(buf);
        }catch(Exception e){
            e.printStackTrace();
            return null;
        }
    }

    static void copy_file(File src_file,File dst_file){
        try{
            FileInputStream in=new FileInputStream(src_file);
            FileOutputStream out=new FileOutputStream(dst_file);
            byte[] buf=new byte[16384];
            int len;
            while((len=in.read(buf))>0){
                out.write(buf,0,len);
            }
            in.close();
            out.close();
        }catch(Exception e){
            e.printStackTrace();
        }
    }

    static Bitmap gen_pressed_bitmap(Bitmap bmp){
        int width=bmp.getWidth();
        int height=bmp.getHeight();
        Bitmap gray_bmp=Bitmap.createBitmap(width,height,Bitmap.Config.ARGB_8888);
        for(int i=0;i<height;i++){
            for(int j=0;j<width;j++){
                int color=bmp.getPixel(j,i);
                int a=color&0xff000000;
                int r=(color>>16)&0xff;
                int g=(color>>8)&0xff;
                int b=color&0xff;
                int gray=(r+g+b)/3;
                int gray_color=a|(gray<<16)|(gray<<8)|0;
                gray_bmp.setPixel(j,i,gray_color);
            }
        }
        return gray_bmp;
    }
    public static void extractAssetsDir(Context context, String assertDir, File outputDir) {
        AssetManager assetManager = context.getAssets();
        try {
            if (!outputDir.exists()) {
                outputDir.mkdirs();
            }

            String[] filesToExtract = assetManager.list(assertDir);
            if (filesToExtract!= null) {
                for (String file : filesToExtract) {
                    File outputFile = new File(outputDir, file);
                    if(outputFile.exists())continue;

                    InputStream in = assetManager.open(assertDir + "/" + file);
                    FileOutputStream out = new FileOutputStream(outputFile);
                    byte[] buffer = new byte[16384];
                    int read;
                    while ((read = in.read(buffer))!= -1) {
                        out.write(buffer, 0, read);
                    }
                    in.close();
                    out.close();
                }
            }
        } catch (IOException e) {
            e.printStackTrace();
        }
    }
    @FunctionalInterface
    public static interface InstallCallback {
        void onInstallComplete(String path);
    }
    static boolean install_custom_driver_from_zip(Activity ctx, Uri uri, InstallCallback cb) {
        try {
            ParcelFileDescriptor pfd = ctx.getContentResolver().openFileDescriptor(uri, "r");
            FileInputStream fis = new FileInputStream(pfd.getFileDescriptor());
            ZipInputStream zis = new ZipInputStream(fis);

            Map<String, byte[]> entries = new HashMap<>();
            for (ZipEntry ze = zis.getNextEntry(); ze != null; ze = zis.getNextEntry()) {
                ByteArrayOutputStream baos = new ByteArrayOutputStream();
                byte[] buffer = new byte[16384];
                int n;
                while ((n = zis.read(buffer)) != -1)
                    baos.write(buffer, 0, n);
                entries.put(ze.getName(), baos.toByteArray());
                zis.closeEntry();
            }

            zis.close();
            fis.close();
            pfd.close();

            String libs_dir_name = Utils.getFileNameFromUri(uri);
            libs_dir_name = libs_dir_name.substring(0, libs_dir_name.lastIndexOf('.'));
            File libs_dir = new File(Application.get_custom_driver_dir(), libs_dir_name);

            String driver_lib_path = null;
            if (entries.containsKey("meta.json")) {
                JSONObject meta = new JSONObject(new String(entries.get("meta.json")));
                if (!meta.has("libraryName")) {
                    Toast.makeText(ctx, "ERR: invalid meta.json", Toast.LENGTH_SHORT).show();
                    return false;
                }
                String driver_lib_name = meta.getString("libraryName");
                if(!entries.containsKey( driver_lib_name)){
                    Toast.makeText(ctx, "ERR: not found "+driver_lib_name, Toast.LENGTH_SHORT).show();
                    return false;
                }

                driver_lib_path = new File(libs_dir, driver_lib_name).getAbsolutePath();
            }

            if(driver_lib_path==null){
                int lib_count=0;
                String lib_name = null;
                for(String entry_name : entries.keySet()){
                    if (entry_name.endsWith(".so")) {
                        lib_name = entry_name;
                        lib_count++;
                    }
                }
                if(lib_count!=1){
                    Toast.makeText(ctx, "ERR: invalid file", Toast.LENGTH_SHORT).show();
                    return false;
                }
                driver_lib_path = new File(libs_dir, lib_name).getAbsolutePath();
            }

            if (!libs_dir.exists()) libs_dir.mkdirs();
            for (Map.Entry<String, byte[]> entry : entries.entrySet()) {
                if (entry.getKey().endsWith(".so")||entry.getKey().equals("meta.json")) {
                    String lib_path = new File(libs_dir, entry.getKey()).getAbsolutePath();
                    FileOutputStream lib_os = new FileOutputStream(lib_path);
                    lib_os.write(entry.getValue());
                    lib_os.close();
                }
            }
            cb.onInstallComplete(driver_lib_path);
            return true;
        } catch (Exception e) {
            Toast.makeText(ctx, e.toString(), Toast.LENGTH_SHORT).show();
            return false;
        }
    }

    //把选中的字体文件拷进字体目录(font_name 是显示名,来自文件选择器),成功后回调字体文件的绝对路径
    static boolean install_custom_font(Activity ctx, Uri uri, String font_name, InstallCallback cb) {
        try {
            File font_dir = Application.get_custom_font_dir();
            if (!font_dir.exists()) font_dir.mkdirs();
            File font_file = new File(font_dir, font_name);

            ParcelFileDescriptor pfd = ctx.getContentResolver().openFileDescriptor(uri, "r");
            FileInputStream font_is = new FileInputStream(pfd.getFileDescriptor());
            FileOutputStream font_os = new FileOutputStream(font_file);

            byte[] buffer = new byte[16384];
            int n;
            while ((n = font_is.read(buffer)) != -1)
                font_os.write(buffer, 0, n);
            font_os.close();
            font_is.close();
            pfd.close();
            cb.onInstallComplete(font_file.getAbsolutePath());
            return true;
        } catch (Exception e) {
            Toast.makeText(ctx, e.toString(), Toast.LENGTH_SHORT).show();
            return false;
        }
    }

    static String read_file_as_str(File f) {
        try {
            FileInputStream in=new FileInputStream(f);
            int size=in.available();
            byte[] buffer=new byte[size];
            in.read(buffer);
            in.close();
            return new String(buffer);
        } catch (IOException e) {
            e.printStackTrace();
            return null;
        }
    }

    public  static byte[] load_assets_file(Context ctx,String asset_file_path) {
        try {
            InputStream in = ctx.getAssets().open(asset_file_path);
            int size = in.available();
            byte[] buffer = new byte[size];
            in.read(buffer);
            in.close();
            return buffer;
        } catch (IOException e) {
            e.printStackTrace();
            return null;
        }
    }
}

