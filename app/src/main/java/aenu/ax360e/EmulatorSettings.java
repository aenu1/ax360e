// SPDX-License-Identifier: WTFPL
package aenu.ax360e;

import android.annotation.SuppressLint;
import android.app.Activity;
import android.content.DialogInterface;
import android.content.Intent;
import android.net.Uri;
import android.os.Bundle;
import android.util.Log;
import android.view.Window;
import android.widget.Toast;

import androidx.activity.OnBackPressedCallback;
import androidx.annotation.NonNull;
import androidx.annotation.Nullable;
import androidx.appcompat.app.AlertDialog;
import androidx.appcompat.app.AppCompatActivity;
import androidx.appcompat.widget.Toolbar;
import androidx.fragment.app.DialogFragment;

import androidx.preference.Preference;
import androidx.preference.PreferenceDataStore;
import androidx.preference.PreferenceFragmentCompat;
import androidx.preference.PreferenceScreen;

import org.json.JSONObject;

import aenu.preference.CheckBoxPreference;
import aenu.preference.ListPreference;
import aenu.preference.SeekBarPreference;


import java.io.File;
import java.util.ArrayList;
import java.util.List;
import java.util.Set;

public class EmulatorSettings extends AppCompatActivity {

    static final String EXTRA_CONFIG_PATH="config_path";

    static final int WARNING_COLOR=0xffff8000;
    static final String Vulkan$vulkan_lib_path="Vulkan|vulkan_lib_path";
    static final String UI$custom_font_path="UI|custom_font_path";

    static final int REQUEST_CODE_SELECT_CUSTOM_DRIVER=6101;
    static final int REQUEST_CODE_SELECT_CUSTOM_FONT=6102;

    //字体文件按扩展名认(ttf/ttc/otf),不分大小写
    static boolean is_font_file(String name){
        if(name==null) return false;
        String lower=name.toLowerCase(java.util.Locale.ROOT);
        return lower.endsWith(".ttf")||lower.endsWith(".ttc")||lower.endsWith(".otf");
    }
    @SuppressLint("ValidFragment")
    public static class SettingsFragment extends PreferenceFragmentCompat implements
            Preference.OnPreferenceClickListener,Preference.OnPreferenceChangeListener{

        boolean is_global;
        String config_path;
        Emulator.Config original_config;
        Emulator.Config config;
        PreferenceScreen root_pref;

        SettingsFragment(String config_path,boolean is_global){
            this.config_path=config_path;
            this.is_global=is_global;
        }

        OnBackPressedCallback back_callback=new OnBackPressedCallback(true) {
            @Override
            public void handleOnBackPressed() {
                String current=SettingsFragment.this.getPreferenceScreen().getKey();
                if (current==null){
                    requireActivity().finish();
                    return;
                }
                int p=current.lastIndexOf('|');
                if (p==-1)
                    setPreferenceScreen(root_pref);
                else
                    setPreferenceScreen(root_pref.findPreference(current.substring(0,p)));
            }
        };

        final PreferenceDataStore data_store=new PreferenceDataStore(){

            public void putString(String key, @Nullable String value) {
                if(config==null) return;
                config.save_config_entry(key,value);
            }

            public void putStringSet(String key, @Nullable Set<String> values) {
                throw new UnsupportedOperationException("Not implemented on this data store");
            }

            public void putInt(String key, int value) {
                if(config==null) return;
                config.save_config_entry(key,Integer.toString(value));
            }

            public void putLong(String key, long value) {
                throw new UnsupportedOperationException("Not implemented on this data store");
            }

            public void putFloat(String key, float value) {
                throw new UnsupportedOperationException("Not implemented on this data store");
            }

            public void putBoolean(String key, boolean value) {
                if(config==null) return;
                config.save_config_entry(key,Boolean.toString(value));
            }

            @Nullable
            public String getString(String key, @Nullable String defValue) {
                if(config==null) return defValue;
                return config.load_config_entry(key);
            }

            @Nullable
            public Set<String> getStringSet(String key, @Nullable Set<String> defValues) {
                //return defValues;
                throw new UnsupportedOperationException("Not implemented on this data store");
            }

            public int getInt(String key, int defValue) {
                if(config==null) return defValue;
                String v=config.load_config_entry(key);
                return v!=null?Integer.parseInt(v):defValue;
            }

            public long getLong(String key, long defValue) {
                throw new UnsupportedOperationException("Not implemented on this data store");
            }

            public float getFloat(String key, float defValue) {
                throw new UnsupportedOperationException("Not implemented on this data store");
            }

            public boolean getBoolean(String key, boolean defValue) {
                if(config==null) return defValue;
                String v=config.load_config_entry(key);
                return v!=null?Boolean.parseBoolean(v):defValue;
            }
        };

        Preference reset_as_default_pref(File _config_file){
            Preference p=new Preference(requireContext());
            p.setTitle(R.string.reset_as_default);
            p.setIconSpaceReserved(false);
            p.setOnPreferenceClickListener(new Preference.OnPreferenceClickListener(){
                public boolean onPreferenceClick(@NonNull Preference preference) {
                    new AlertDialog.Builder(requireContext())
                            .setMessage(getString(R.string.reset_as_default)+"?")
                            .setPositiveButton(android.R.string.ok, new DialogInterface.OnClickListener() {
                                @Override
                                public void onClick(DialogInterface dialog, int which) {
                                    if (config!=null) {
                                        config.close_config_file();
                                        config=null;
                                    }
                                    if(original_config!=null){
                                        original_config.close_config();
                                        original_config=null;
                                    }
                                    Utils.copy_file(Application.get_default_config_file(),_config_file);
                                    requireActivity().finish();
                                }
                            })
                            .setNegativeButton(android.R.string.cancel, null)
                            .create().show();
                    return true;
                }
            });
            return p;
        }

        Preference reset_as_global_pref(){
            Preference p=new Preference(requireContext());
            p.setTitle(R.string.use_global_config);
            p.setIconSpaceReserved(false);
            p.setOnPreferenceClickListener(new Preference.OnPreferenceClickListener(){
                public boolean onPreferenceClick(@NonNull Preference preference) {
                    new AlertDialog.Builder(requireContext())
                            .setMessage(getString(R.string.use_global_config)+"?")
                            .setPositiveButton(android.R.string.ok, new DialogInterface.OnClickListener() {
                                @Override
                                public void onClick(DialogInterface dialog, int which) {
                                    if (config!=null) {
                                        config.close_config_file();
                                        config=null;
                                    }
                                    if(original_config!=null){
                                        original_config.close_config();
                                        original_config=null;
                                    }

                                    new File(config_path).delete();
                                    requireActivity().finish();
                                }
                            })
                            .setNegativeButton(android.R.string.cancel, null)
                            .create().show();
                    return true;
                }
            });
            return p;
        }

        public void setPreferenceScreen(PreferenceScreen preferenceScreen){
            super.setPreferenceScreen(preferenceScreen);
            CharSequence title=preferenceScreen.getTitle();
            if(title==null)
                title=getString(R.string.settings);
            EmulatorSettings settings=(EmulatorSettings) requireActivity();
            if(settings.getSupportActionBar()!=null) {
                settings.getSupportActionBar().setTitle(title);
            }
        }

        @Override
        public void onCreatePreferences(@Nullable Bundle savedInstanceState, @Nullable String rootKey) {

            if(rootKey!=null) throw new RuntimeException();
            getPreferenceManager().setPreferenceDataStore(data_store);
            setPreferencesFromResource(R.xml.emulator_settings, rootKey);
            root_pref=getPreferenceScreen();

            if(is_global) {
                root_pref.addPreference(reset_as_default_pref(Application.get_global_config_file()));
            }
            else{
                root_pref.addPreference(reset_as_default_pref(new File(config_path)));
                root_pref.addPreference(reset_as_global_pref());
            }

            requireActivity().getOnBackPressedDispatcher().addCallback(back_callback);

            if(!new File(config_path).exists()){
                root_pref.setEnabled(false);
                Toast.makeText(requireContext(), config_path, Toast.LENGTH_LONG).show();
                return;
            }

            try{
                config=Emulator.Config.open_config_file(config_path);
                original_config=Emulator.Config.open_config_from_string(Application.load_default_config_str(getContext()));
            }catch(Exception e){
                Log.e("EmulatorSettings",e.toString());
                root_pref.setEnabled(false);
                return;
            }



                                                                                    final String[] BOOL_KEYS={
                "APU|apu_aaudio_log_stats",
                "APU|enable_xmp",
                "APU|ffmpeg_verbose",
                "APU|mute",
                "APU|use_dedicated_xma_thread",
                "CPU|break_on_unimplemented_instructions",
                "CPU|clock_no_scaling",
                "CPU|clock_source_raw",
                "CPU|disable_context_promotion",
                "CPU|disable_instruction_infocache",
                "CPU|disable_prefetch_and_cachecontrol",
                "CPU|disassemble_functions",
                "CPU|dump_translated_hir_functions",
                "CPU|emit_inline_mmio_checks",
                "CPU|emit_mmio_aware_stores_for_recorded_exception_addresses",
                "CPU|enable_early_precompilation",
                "CPU|full_optimization_even_with_debug",
                "CPU|ignore_trap_instructions",
                "CPU|inline_mmio_access",
                "CPU|no_reserved_ops",
                "CPU|permit_float_constant_evaluation",
                "CPU|record_mmio_access_exceptions",
                "CPU|store_all_context_values",
                "CPU|validate_hir",
                "CPU|writable_code_segments",
                "Display|fullscreen",
                "Display|host_present_from_non_ui_thread",
                "Display|postprocess_dither",
                "Display|present_letterbox",
                "Display|present_render_pass_clear",
                "GPU|async_shader_compilation",
                "GPU|clear_memory_page_state",
                "GPU|depth_bias_shader_offset",
                "GPU|depth_float24_convert_in_pixel_shader",
                "GPU|depth_float24_round",
                "GPU|draw_resolution_scaled_texture_offsets",
                "GPU|force_depth_clamp",
                "GPU|gpu_3d_to_2d_texture",
                "GPU|gpu_allow_invalid_fetch_constants",
                "GPU|gpu_allow_invalid_upload_range",
                "GPU|mulsc_round_toward_zero",
                "GPU|native_stencil_value_output",
                "GPU|occlusion_query_full_counters",
                "GPU|occlusion_query_viz",
                "GPU|readback_memexport",
                "GPU|readback_resolve_half_pixel_offset",
                "GPU|resolve_resolution_scale_fill_half_pixel_offset",
                "GPU|spirv_disable_rounding_mode_rte",
                "GPU|vsync",
                "GPU|window_offset_in_edram",
                "GPU|xenos_sample_positions",
                "GPU|Debug|aliased_depth_read_only",
                "GPU|Debug|debug_msaa_2x_as_4x",
                "GPU|Debug|depth_transfer_not_equal_test",
                "GPU|Debug|execute_unclipped_draw_vs_on_cpu",
                "GPU|Debug|execute_unclipped_draw_vs_on_cpu_for_psi_render_backend",
                "GPU|Debug|execute_unclipped_draw_vs_on_cpu_with_scissor",
                "GPU|Debug|force_convert_line_loops_to_strips",
                "GPU|Debug|force_convert_quad_lists_to_triangle_lists",
                "GPU|Debug|force_convert_triangle_fans_to_lists",
                "GPU|Debug|gamma_render_target_as_unorm16",
                "GPU|Debug|half_pixel_offset",
                "GPU|Debug|ignore_32bit_vertex_index_support",
                "GPU|Debug|mrt_edram_used_range_clamp_to_min",
                "GPU|Debug|no_discard_stencil_in_transfer_pipelines",
                "GPU|Debug|non_seamless_cube_map",
                "GPU|Debug|snorm16_render_target_full_range",
                "GPU|Debug|store_shaders",
                "GPU|Debug|tiled_shared_memory",
                "GPU|Debug|trace_gpu_stream",
                "General|allow_game_relative_writes",
                "General|allow_plugins",
                "General|apply_patches",
                "General|controller_hotkeys",
                "General|debug",
                "General|disable_doubleclick_fullscreen",
                "General|discord",
                "HID|guide_button",
                "HID|vibration",
                "Kernel|allow_avatar_initialization",
                "Kernel|allow_incompatible_title_update",
                "Kernel|allow_mic_initialization",
                "Kernel|apply_title_update",
                "Kernel|guest_scheduler",
                "Kernel|ignore_thread_affinities",
                "Kernel|ignore_thread_priorities",
                "Kernel|kernel_cert_monitor",
                "Kernel|kernel_debug_monitor",
                "Kernel|kernel_pix",
                "Kernel|sched_async_preempt",
                "Kernel|sched_trace",
                "Kernel|sched_yield_to_lower",
                "Kernel|staging_mode",
                "Logging|disassemble_pm4",
                "Logging|flush_log",
                "Logging|log_guest_driven_gpu_register_written_values",
                "Logging|log_high_frequency_kernel_calls",
                "Logging|log_ringbuffer_kickoff_initiator_bts",
                "Logging|log_string_format_kernel_calls",
                "Logging|log_to_debugprint",
                "Logging|log_to_stdout",
                "Memory|ignore_offset_for_ranged_allocations",
                "Memory|protect_on_release",
                "Memory|protect_zero",
                "Memory|scribble_heap",
                "Memory|writable_executable_memory",
                "UI|headless",
                "UI|profiler_dpi_scaling",
                "UI|show_achievement_notification",
                "UI|show_fps_overlay",
                "UI|show_profiler",
                "UI|storage_selection_dialog",
                "Video|enable_3d_mode",
                "Video|interlaced",
                "Vulkan|adrenotools_force_max_clocks",
                "Vulkan|vulkan_allow_present_mode_fifo_relaxed",
                "Vulkan|vulkan_allow_present_mode_immediate",
                "Vulkan|vulkan_allow_present_mode_mailbox",
                "Vulkan|vulkan_log_debug_messages",
                "Vulkan|vulkan_semaphore_reuse_workaround",
                "Vulkan|vulkan_sparse_shared_memory",
                "Vulkan|vulkan_validation",
                "a64|a64_enable_host_guest_stack_synchronization",
            };
                                                                                    final String[] INT_KEYS={
                "APU|apu_aaudio_buffer_bursts",
                "GPU|draw_resolution_scale_x",
                "GPU|draw_resolution_scale_y",
                "GPU|Debug|texture_cache_memory_limit_hard",
                "GPU|Debug|texture_cache_memory_limit_soft",
                "General|priority_class",
                "General|recent_titles_entry_amount",
                "General|time_scalar",
                "Memory|mmap_address_high",
                "Memory|scribble_heap_value",
                "UI|font_size",
                "UI|window_size_x",
                "UI|window_size_y",
                "Video|custom_internal_display_resolution_x",
                "Video|custom_internal_display_resolution_y",
            };
                                                                                    final String[] STRING_ARR_KEYS={
                "APU|apu",
                "APU|xma_decoder",
                "CPU|cpu",
                "Content|license_mask",
                "Display|postprocess_antialiasing",
                "Display|postprocess_scaling_and_sharpening",
                "GPU|anisotropic_override",
                "GPU|gpu",
                "GPU|occlusion_query",
                "GPU|readback_resolve",
                "GPU|render_target_path_vulkan",
                "HID|hid",
                "Kernel|console_type",
                "Kernel|kernel_display_gamma_type",
                "Logging|log_level",
                "UI|fps_overlay_position",
                "Video|avpack",
            };


                                                                                    final String[] NODE_KEYS={
                "APU",
                "CPU",
                "Content",
                "Display",
                "GPU",
                "GPU|Debug",
                "General",
                "HID",
                "Kernel",
                "Logging",
                "Memory",
                "UI",
                "Video",
                "Vulkan",
                "a64",
            };


            for (String key:BOOL_KEYS){
                CheckBoxPreference pref=findPreference(key);
                String val_str=config.load_config_entry(key);
                if (val_str!=null) {
                    boolean val=Boolean.parseBoolean(val_str);
                    pref.setChecked(val);
                    setup_pref_title_color(pref,val_str);
                    //setup_config_dependency(pref,val_str);
                }
                pref.setOnPreferenceChangeListener(this);
                pref.setPreferenceDataStore(data_store);
            }

            for (String key:INT_KEYS){
                SeekBarPreference pref=findPreference(key);
                String val_str=config.load_config_entry(key);
                if (val_str!=null) {
                    //FIXME
                    try {
                        int val = Integer.parseInt(val_str);
                        pref.setValue(val);
                        setup_pref_title_color(pref,val_str);
                        //setup_config_dependency(pref,val_str);
                    } catch (NumberFormatException e) {
                        pref.setEnabled(false);
                    }
                }

                pref.setOnPreferenceChangeListener(this);
                pref.setPreferenceDataStore(data_store);
            }

            /* Preference.OnPreferenceChangeListener list_pref_change_listener=new Preference.OnPreferenceChangeListener() {
                @Override
                public boolean onPreferenceChange(@NonNull Preference preference, Object newValue) {
                    ListPreference pref=(ListPreference) preference;
                    CharSequence value=(CharSequence) newValue;
                    CharSequence[] values=pref.getEntryValues();
                    CharSequence[] entries=pref.getEntries();
                    for (int i=0;i<values.length;i++){
                        if (values[i].equals(value)){
                            pref.setSummary(entries[i]);
                            break;
                        }
                    }
                    return true;
                }
            };*/
            for (String key:STRING_ARR_KEYS){
                ListPreference pref=findPreference(key);
                String val_str=config.load_config_entry(key);
                if (val_str!=null) {
                    pref.setValue(val_str);
                    pref.setSummary(pref.getEntry());
                    setup_pref_title_color(pref,val_str);
                    //setup_config_dependency(pref,val_str);
                }
                pref.setOnPreferenceChangeListener(this);
                pref.setPreferenceDataStore(data_store);
            }

            for (String key:NODE_KEYS){
                PreferenceScreen pref=findPreference(key);
                pref.setOnPreferenceClickListener(this);
            }


            findPreference(Vulkan$vulkan_lib_path).setOnPreferenceClickListener(this);
            setup_costom_driver_library_path(config.load_config_entry(Vulkan$vulkan_lib_path));
            findPreference(UI$custom_font_path).setOnPreferenceClickListener(this);
            setup_custom_font_path(config.load_config_entry(UI$custom_font_path));
            if(!Emulator.get.support_custom_driver()){
                findPreference(Vulkan$vulkan_lib_path).setEnabled(false);
            }
            //强制最大频率是adrenotools的功能,Mali等设备上无效
            if(!Emulator.get.is_adreno_device()){
                findPreference("Vulkan|adrenotools_force_max_clocks").setEnabled(false);
            }
        }


        @Override
        public void onDisplayPreferenceDialog( @NonNull Preference pref) {
            if (pref instanceof SeekBarPreference) {
                final DialogFragment f = SeekBarPreference.SeekBarPreferenceFragmentCompat.newInstance(pref.getKey());
                f.setTargetFragment(this, 0);
                f.show(getParentFragmentManager(), "DIALOG_FRAGMENT_TAG");
                return;
            }
            super.onDisplayPreferenceDialog(pref);
        }

        @Override
        public void onDestroy() {
            super.onDestroy();
            if (config!=null)
                config.close_config_file();
        }

        /*@Override
        public boolean onPreferenceChange(Preference preference, Object newValue) {
            Log.i("onPreferenceChange",preference.getKey()+" "+newValue);
            if (preference instanceof CheckBoxPreference){
                config.save_config_entry(preference.getKey(),newValue.toString());
            }else if (preference instanceof ListPreference){
                config.save_config_entry(preference.getKey(),newValue.toString());
            }else if (preference instanceof SeekBarPreference){
                config.save_config_entry(preference.getKey(),newValue.toString());
            }
            return true;
        }*/


        @Override
        public boolean onPreferenceClick(@NonNull Preference preference) {
            if(preference.getKey().equals(Vulkan$vulkan_lib_path)){
                show_select_custom_driver_list();
                return false;
            }
            if(preference.getKey().equals(UI$custom_font_path)){
                show_select_custom_font_list();
                return false;
            }
            if(preference instanceof PreferenceScreen){
                setPreferenceScreen(root_pref.findPreference(preference.getKey()));
                return false;
            }
            return false;
        }

        void create_list_dialog(String title, String[] items, DialogInterface.OnClickListener listener){
            AlertDialog.Builder builder = new AlertDialog.Builder(getContext());
            builder.setTitle(title)
                    .setItems(items, listener)
                    .setNegativeButton(android.R.string.cancel, null);
            builder.create().show();
        }

        void show_select_custom_driver_list(){
            File[] files=Application.get_custom_driver_dir().listFiles();
            if(files==null||files.length==0){
                create_list_dialog(getString(R.string.es_vulkan_vulkan_lib_path)
                        , new String[]{getString(R.string._default),getString(R.string.driver_library_path_dialog_add_hint)}, new DialogInterface.OnClickListener() {
                            @Override
                            public void onClick(DialogInterface dialog, int which) {
                                dialog.dismiss();
                                if(which==0)
                                    config.save_config_entry(Vulkan$vulkan_lib_path,"default");//FIXME:
                                else
                                    request_select_custom_driver_file();
                            }
                        });
                return;
            }

            String  items[]=new String[files.length+2];
            items[0]=getString(R.string._default);
            for(int i=0;i<files.length;i++){
                items[i+1]=driver_item_name(files[i]);
            }
            items[files.length+1]=getString(R.string.driver_library_path_dialog_add_hint);
            create_list_dialog(getString(R.string.es_vulkan_vulkan_lib_path), items, new DialogInterface.OnClickListener() {
                @Override
                public void onClick(DialogInterface dialog, int which) {
                    dialog.dismiss();
                    if(which==0){
                        config.save_config_entry(Vulkan$vulkan_lib_path,"default");//FIXME:
                        setup_costom_driver_library_path(null);
                    }
                    else if(which==files.length+1){
                        request_select_custom_driver_file();
                    }else{
                        String item=items[which];
                        // 条目为空表示该目录内没有可识别的驱动库:
                        // 不能new File(parent,""),那会回退成父目录被存进配置
                        if(item==null||item.isEmpty())
                            return;
                        File f=new File(files[which-1].getParentFile(),item);
                        setup_costom_driver_library_path(f.getAbsolutePath());
                    }
                }
            });
        }

        // 驱动目录在列表中的显示名("目录名/驱动文件名");找不到驱动库文件时返回空串
        // (列表项不能为null,否则对话框适配器崩)
        String driver_item_name(File driver_entry){
            if(driver_entry.isFile())
                return driver_entry.getName();

            File[] sub_files=driver_entry.listFiles();
            if(sub_files==null||sub_files.length==0)
                return "";
            if(sub_files.length==1&&!sub_files[0].getName().equals("meta.json"))
                return driver_entry.getName()+"/"+sub_files[0].getName();

            File json_f=new File(driver_entry, "meta.json");
            if(json_f.exists()){
                try {
                    JSONObject json = new JSONObject(Utils.read_file_as_str(json_f));
                    return driver_entry.getName()+"/"+json.getString("libraryName");
                } catch (Exception e) {
                    // meta.json无效,继续按文件名挑
                }
            }

            // 多文件且无(或无效的)meta.json,如手动放入的驱动目录:挑Vulkan驱动.so。
            // 优先libvulkan*,其次Mesa系命名(mali-panvk的libvulkan_panfrost.so等)
            String pick=null;
            for(File sf:sub_files){
                String n=sf.getName();
                if(sf.isFile()&&n.endsWith(".so")&&n.startsWith("libvulkan")){pick=n;break;}
            }
            if(pick==null)for(File sf:sub_files){
                String n=sf.getName().toLowerCase();
                if(sf.isFile()&&n.endsWith(".so")&&(n.contains("panvk")||n.contains("panfrost"))){pick=sf.getName();break;}
            }
            return pick!=null?driver_entry.getName()+"/"+pick:"";
        }
        void request_select_custom_driver_file(){
            Intent intent=new Intent(Intent.ACTION_OPEN_DOCUMENT);
            intent.addCategory(Intent.CATEGORY_OPENABLE);
            intent.setType("*/*");
            ((Activity)requireActivity()).startActivityForResult(intent, REQUEST_CODE_SELECT_CUSTOM_DRIVER);
        }
        //字体目录里的字体文件列表:默认 / 已添加的字体 / 添加(选文件拷进字体目录)
        void show_select_custom_font_list(){
            File[] files=Application.get_custom_font_dir().listFiles();
            List<File> fonts=new ArrayList<>();
            if(files!=null){
                for(File f:files){
                    if(f.isFile()&&is_font_file(f.getName())) fonts.add(f);
                }
            }
            String items[]=new String[fonts.size()+2];
            items[0]=getString(R.string._default);
            for(int i=0;i<fonts.size();i++){
                items[i+1]=fonts.get(i).getName();
            }
            items[fonts.size()+1]=getString(R.string.font_file_path_dialog_add_hint);
            create_list_dialog(getString(R.string.es_ui_custom_font_path), items, new DialogInterface.OnClickListener() {
                @Override
                public void onClick(DialogInterface dialog, int which) {
                    dialog.dismiss();
                    if(which==0)
                        setup_custom_font_path(null);
                    else if(which==fonts.size()+1)
                        request_select_custom_font_file();
                    else
                        setup_custom_font_path(fonts.get(which-1).getAbsolutePath());
                }
            });
        }
        void request_select_custom_font_file(){
            Intent intent=new Intent(Intent.ACTION_OPEN_DOCUMENT);
            intent.addCategory(Intent.CATEGORY_OPENABLE);
            intent.setType("*/*");
            ((Activity)requireActivity()).startActivityForResult(intent, REQUEST_CODE_SELECT_CUSTOM_FONT);
        }
        //键可能不在默认配置里，load 返回 null 时按隐含默认值处理
        boolean is_config_value_modify(String key,String cur_val){
            if(original_config==null) return false;
            String orig=original_config.load_config_entry(key);
            if(orig==null)
                return cur_val!=null&&Boolean.parseBoolean(cur_val);
            return !orig.equals(cur_val);
        }
        void setup_pref_title_color(Preference preference,String cur_val){
            if(preference instanceof CheckBoxPreference){
                CheckBoxPreference pref=(CheckBoxPreference) preference;
                pref.set_is_modify_color(is_config_value_modify(pref.getKey(),cur_val));
            }
            else if(preference instanceof SeekBarPreference){
                SeekBarPreference pref=(SeekBarPreference) preference;
                pref.set_is_modify_color(is_config_value_modify(pref.getKey(),cur_val));
            }
            else if(preference instanceof ListPreference){
                ListPreference pref=(ListPreference) preference;
                pref.set_is_modify_color(is_config_value_modify(pref.getKey(),cur_val));
            }
        }
        void setup_costom_driver_library_path(String new_path) {
            final String key=Vulkan$vulkan_lib_path;
            final String _default_path=getString(R.string._default);
            if(new_path==null||new_path.isEmpty()){
                findPreference( key).setSummary(_default_path);
                return;
            }

            config.save_config_entry(key,new_path);
            if(new_path.equals("default"))//FIXME:
                findPreference(key).setSummary(_default_path);
            else
                findPreference(key).setSummary(new_path);
        }
        //空路径,或字体文件已经不在了(被删):回到内置的默认字体。
        //摘要只显示文件名,完整路径一行放不下。
        void setup_custom_font_path(String new_path) {
            final String key=UI$custom_font_path;
            if(new_path==null||new_path.isEmpty()||!new File(new_path).isFile()){
                config.save_config_entry(key,"");
                findPreference(key).setSummary(getString(R.string.es_hint_ui_custom_font_path));
                return;
            }

            config.save_config_entry(key,new_path);
            findPreference(key).setSummary(new File(new_path).getName());
        }
        @Override
        public boolean onPreferenceChange(@NonNull Preference preference, Object newValue) {
            if(preference instanceof CheckBoxPreference){
                CheckBoxPreference pref=(CheckBoxPreference) preference;
                String value=Boolean.toString((boolean)newValue);
                setup_pref_title_color(pref,value);
                //setup_config_dependency(pref,value);
                return true;
            }
            else if(preference instanceof SeekBarPreference){
                SeekBarPreference pref=(SeekBarPreference) preference;
                String value=Integer.toString((int)newValue);
                setup_pref_title_color(pref,value);
                //setup_config_dependency(pref,value);
                return true;
            }
            else if(preference instanceof ListPreference){
                ListPreference pref=(ListPreference) preference;
                CharSequence value=(CharSequence) newValue;
                CharSequence[] values=pref.getEntryValues();
                CharSequence[] entries=pref.getEntries();
                for (int i=0;i<values.length;i++){
                    if (values[i].equals(value)){
                        pref.setSummary(entries[i]);
                        break;
                    }
                }
                setup_pref_title_color(pref,value.toString());
                //setup_config_dependency(pref,value.toString());
                return true;
            }

            return false;
        }
    }

    SettingsFragment fragment;
    @Override
    protected void onCreate(Bundle savedInstanceState) {

        supportRequestWindowFeature(Window.FEATURE_NO_TITLE);
        super.onCreate(savedInstanceState);

        Utils.setup_system_bars_appearance(this);

        setContentView(R.layout.activity_emulator_settings);

        Toolbar toolbar = findViewById(R.id.toolbar);
        setSupportActionBar(toolbar);
        if(getSupportActionBar()!=null) {
            getSupportActionBar().setTitle(getString(R.string.settings));
        }
        toolbar.setNavigationOnClickListener(v -> onBackPressed());

        String config_path=getIntent().getStringExtra(EXTRA_CONFIG_PATH);


        if(config_path!=null) {
            fragment=new SettingsFragment(config_path,false);
        }
        else{
            fragment=new SettingsFragment(Application.get_global_config_file().getAbsolutePath(),true);
        }

        getSupportFragmentManager().beginTransaction().replace(R.id.settings_container,fragment).commit();
    }

    @Override
    public void onActivityResult(int requestCode, int resultCode, @Nullable Intent data) {
        super.onActivityResult(requestCode, resultCode, data);

        if (resultCode != RESULT_OK || data == null) return;

        Uri uri=data.getData();
        String file_name = Utils.getFileNameFromUri(uri);

        switch (requestCode){
            case REQUEST_CODE_SELECT_CUSTOM_DRIVER:
                if(file_name.endsWith(".zip"))
                    Utils.install_custom_driver_from_zip(this,uri,(path)->{ fragment.setup_costom_driver_library_path(path);});
                break;
            case REQUEST_CODE_SELECT_CUSTOM_FONT:
                if(is_font_file(file_name))
                    Utils.install_custom_font(this,uri,file_name,(path)->{ fragment.setup_custom_font_path(path);});
                break;
        }
    }
}
