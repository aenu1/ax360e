package aenu.ax360e;

import android.app.Activity;
import android.app.AlertDialog;
import android.app.Dialog;
import android.content.DialogInterface;
import android.content.res.Configuration;
import android.graphics.Rect;
import android.graphics.Typeface;
import android.graphics.drawable.ColorDrawable;
import android.os.Handler;
import android.text.InputType;
import android.text.TextUtils;
import android.util.Log;
import android.view.Gravity;
import android.view.MotionEvent;
import android.view.View;
import android.view.ViewGroup;
import android.view.ViewTreeObserver;
import android.view.Window;
import android.view.WindowManager;
import android.widget.AbsListView;
import android.widget.AdapterView;
import android.widget.ArrayAdapter;
import android.widget.BaseAdapter;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.CompoundButton;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ListView;
import android.widget.ScrollView;
import android.widget.Spinner;
import android.widget.TextView;
import android.view.inputmethod.EditorInfo;
import android.widget.Toast;

import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

/**
 * 游戏内金手指界面:内存搜索、写入、锁定。
 *
 * 引擎在 xenia/cheat_engine(与 Windows 版共用),经 aenu.ax360e.Emulator 的 cheat_* native
 * 方法访问。搜索在后台线程做(全内存搜索要几百毫秒到几秒);搜索进行中界面线程不能调
 * cheat_scan_state / cheat_get_results —— 引擎的扫描锁要等搜索结束才放开,跟着阻塞会 ANR。
 * 由 EmulatorActivity 在暂停菜单里打开;窗口开着期间游戏保持暂停(owner_menu)。
 *
 * 布局:窗口铺满屏幕。游戏是横屏的,整屏只有四百 dp 左右高,所以横屏时左右两栏 ——
 * 左栏条件/按钮(可滚动),右栏结果列表;竖屏时上下排。
 */
public class CheatDialog extends Dialog {
    static final int PAGE_SIZE=200;
    static final String FOCUS_TAG="ax360e-cheat";
    // "现在的值"隔多久刷新一次。
    static final long REFRESH_MS=800;
    // 搜索之后变了的值用这个颜色标出来。
    static final int CHANGED_COLOR=0xFFB89600;

    final Activity act;
    final Handler ui=new Handler();
    final int default_text_color;

    boolean tab_cheats=false;
    boolean last_landscape=false;
    Button tab_search_button, tab_cheats_button;
    TextView title_view;
    // 页签内容的容器:横屏时左右两栏,竖屏时上下排。
    LinearLayout page_host;
    // 搜索页:[条件 + 按钮] [翻页 + 结果列表]
    ScrollView search_controls;
    LinearLayout search_results;
    // 金手指页:[按钮 + 概况] [金手指列表]
    ScrollView cheats_controls;
    LinearLayout cheats_list_pane;
    // 两栏之间的分隔线(只有横屏用)。
    View search_divider, cheats_divider;
    // 底部一行:十六进制开关 + 状态文字(两个页签共用)。
    CheckBox hex_check;
    TextView status_view;
    String status_text="";
    boolean status_error=false;
    LinearLayout bottom_row;

    // ---- 搜索页 ----
    Spinner type_spinner, op_spinner;
    CheckBox aligned_check;
    EditText value_edit, value2_edit, range_from_edit, range_to_edit;
    Button new_button, next_button, reset_button, prev_button, next_page_button;
    TextView page_view;
    ListView results_list;
    final ResultAdapter results_adapter=new ResultAdapter();
    final List<Result> results=new ArrayList<>();
    // 搜索线程在跑;期间界面线程不碰引擎的扫描部分。
    volatile boolean searching=false;
    // 引擎里搜索会话的状态(上次从 native 取回的)。
    boolean session_active=false, session_listable=false;
    int session_type=Emulator.CHEAT_TYPE_U32;
    boolean last_op_unknown=false;
    long page_no=0, pages=1;
    // 控件正在被程序改写,别把回调当成用户操作。
    boolean syncing=false;
    boolean results_scrolling=false, cheats_scrolling=false;
    // 手指正按在列表上。按下和抬起之间如果刷新了列表,ListView 会把这次点击丢掉。
    boolean results_touched=false, cheats_touched=false;

    // ---- 金手指页 ----
    TextView summary_view;
    ListView cheats_list;
    final CheatAdapter cheats_adapter=new CheatAdapter();
    final List<Cheat> cheats=new ArrayList<>();

    volatile boolean closed=false;
    // 搜索代次:只认最新一次搜索的结果。
    int generation=0;
    // 有搜索线程在跑(跨窗口实例:窗口关了搜索线程还在跑,重开窗口时要知道)。
    static volatile boolean search_in_flight=false;

    final Runnable refresh_run=new Runnable(){
        @Override
        public void run(){
            if(closed) return;
            refresh_values();
            ui.postDelayed(this,REFRESH_MS);
        }
    };

    public CheatDialog(Activity act){
        super(act);
        this.act=act;
        default_text_color=new TextView(act).getCurrentTextColor();
        // 标题栏不要(页签按钮已经说明这是什么窗口),高度留给内容。
        requestWindowFeature(Window.FEATURE_NO_TITLE);
        build_views();
    }

    static final class Result{
        long address;
        String previous, now;
        boolean readable;
    }

    static final class Cheat{
        int id;
        String name;
        long address;
        int type;
        String value_text, now_text;
        boolean enabled, frozen;
    }

    // ------------------------------------------------------------------
    // 界面搭建
    // ------------------------------------------------------------------

    int dp(int v){
        return (int)(v*act.getResources().getDisplayMetrics().density+0.5f);
    }

    LinearLayout column(){
        LinearLayout l=new LinearLayout(act);
        l.setOrientation(LinearLayout.VERTICAL);
        return l;
    }

    LinearLayout row(){
        LinearLayout l=new LinearLayout(act);
        l.setOrientation(LinearLayout.HORIZONTAL);
        l.setGravity(Gravity.CENTER_VERTICAL);
        return l;
    }

    Button button(int text, View.OnClickListener listener){
        Button b=new Button(act);
        b.setText(text);
        b.setMinWidth(0);
        b.setMinimumWidth(0);
        b.setPadding(dp(8),0,dp(8),0);
        b.setOnClickListener(listener);
        return b;
    }

    EditText edit(int hint){
        EditText e=new EditText(act);
        e.setHint(hint);
        e.setSingleLine();
        e.setInputType(InputType.TYPE_CLASS_TEXT);
        e.setSelectAllOnFocus(true);
        // 横屏下输入法默认把单行输入框抽成全屏编辑条,输完一个还得点"下一步"才看得到界面;
        // 关掉它,键盘贴在下面、界面照常显示。
        e.setImeOptions(EditorInfo.IME_FLAG_NO_EXTRACT_UI|EditorInfo.IME_ACTION_DONE);
        e.setOnFocusChangeListener(new View.OnFocusChangeListener(){
            @Override
            public void onFocusChange(View v, boolean has){
                Log.d(FOCUS_TAG,"edit focus "+(has?"+":"-")+" "+((TextView)v).getHint());
                if(has) hide_status_row_for_keyboard();
            }
        });
        return e;
    }

    // 行里按内容宽度摆的控件。不传布局参数时 LinearLayout 默认给 MATCH_PARENT,
    // 会把同一行里别的控件挤出去(真机上"对齐"复选框就被裁掉了一个字)。
    LinearLayout.LayoutParams wrap(){
        return new LinearLayout.LayoutParams(ViewGroup.LayoutParams.WRAP_CONTENT,
                ViewGroup.LayoutParams.WRAP_CONTENT);
    }

    CheckBox check(int text, boolean checked){
        CheckBox c=new CheckBox(act);
        c.setText(text);
        c.setChecked(checked);
        return c;
    }

    Spinner spinner(int entries, int selection){
        Spinner s=new Spinner(act);
        ArrayAdapter<CharSequence> adapter=ArrayAdapter.createFromResource(
                act,entries,android.R.layout.simple_spinner_item);
        adapter.setDropDownViewResource(android.R.layout.simple_spinner_dropdown_item);
        s.setAdapter(adapter);
        s.setSelection(selection);
        return s;
    }

    // 一行高的分隔线;横屏两栏之间用。
    View divider(boolean vertical){
        View v=new View(act);
        v.setBackgroundColor(0x40FFFFFF);
        v.setLayoutParams(vertical
                ?new LinearLayout.LayoutParams(dp(1),ViewGroup.LayoutParams.MATCH_PARENT)
                :new LinearLayout.LayoutParams(ViewGroup.LayoutParams.MATCH_PARENT,dp(1)));
        return v;
    }

    void build_views(){
        final LinearLayout root=column();
        root.setPadding(dp(8),dp(4),dp(8),dp(4));

        // 顶栏:两个页签 + 游戏名 + 关闭按钮。
        LinearLayout tabs=row();
        tab_search_button=button(R.string.cheat_tab_search,v->show_tab(false));
        tab_cheats_button=button(R.string.cheat_tab_cheats,v->show_tab(true));
        title_view=new TextView(act);
        title_view.setSingleLine();
        title_view.setEllipsize(TextUtils.TruncateAt.END);
        title_view.setGravity(Gravity.CENTER);
        title_view.setTextSize(13);
        title_view.setPadding(dp(8),0,dp(8),0);
        Button close_button=button(R.string.cheat_close,v->dismiss());
        tabs.addView(tab_search_button,new LinearLayout.LayoutParams(dp(110),dp(42)));
        tabs.addView(tab_cheats_button,new LinearLayout.LayoutParams(dp(110),dp(42)));
        tabs.addView(title_view,new LinearLayout.LayoutParams(0,ViewGroup.LayoutParams.WRAP_CONTENT,1f));
        tabs.addView(close_button,new LinearLayout.LayoutParams(dp(88),dp(42)));
        root.addView(tabs);

        page_host=column();
        root.addView(page_host,new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,0,1f));

        build_search_page();
        build_cheats_page();

        bottom_row=row();
        hex_check=check(R.string.cheat_hex_values,false);
        hex_check.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener(){
            @Override
            public void onCheckedChanged(CompoundButton b,boolean checked){
                if(syncing) return;
                refresh_results();
                refresh_cheats();
            }
        });
        status_view=new TextView(act);
        status_view.setPadding(dp(8),dp(2),dp(8),dp(2));
        status_view.setTextSize(12);
        status_view.setMaxLines(2);
        status_view.setEllipsize(TextUtils.TruncateAt.END);
        bottom_row.addView(hex_check,wrap());
        bottom_row.addView(status_view,new LinearLayout.LayoutParams(
                0,ViewGroup.LayoutParams.WRAP_CONTENT,1f));
        root.addView(bottom_row);

        setContentView(root);
        layout_pages();
        apply_visibility();
        // Dialog 没有 onConfigurationChanged:旋转(Activity 自己处理,不重建)之后跟着重新布局,
        // 所以在这里看配置里的方向;键盘把窗口压矮/放开时收起或放回底部状态行。
        root.addOnLayoutChangeListener(new View.OnLayoutChangeListener(){
            @Override
            public void onLayoutChange(View v,int l,int t,int r,int b,
                                       int ol,int ot,int or,int ob){
                if((r-l)<=0||(b-t)<=0) return;
                final boolean landscape=is_landscape();
                final boolean short_window=(b-t)<dp(SHORT_WINDOW_DP);
                final boolean rotate=landscape!=last_landscape;
                if(!rotate&&short_window==last_short) return;
                last_landscape=landscape;
                last_short=short_window;
                v.post(new Runnable(){
                    @Override
                    public void run(){
                        if(closed) return;
                        if(rotate){
                            layout_pages();
                            apply_visibility();
                        }
                        apply_window_height(short_window);
                    }
                });
            }
        });
    }

    // 窗口矮于这个高度(横屏弹出键盘时)就收起底部状态行。
    static final int SHORT_WINDOW_DP=250;
    boolean last_short=false;

    final Runnable restore_status_row=new Runnable(){
        @Override
        public void run(){
            if(!closed&&!last_short) bottom_row.setVisibility(View.VISIBLE);
        }
    };

    // 输入框一拿到焦点就先收起底部状态行,不等键盘真的把窗口压矮。横屏下键盘只给窗口留不到
    // 一百 dp:页签栏和底部状态行占满之后内容区是 0 高,而 0 尺寸的视图不许持有焦点 ——
    // 框架在 View.sizeChange 里直接把内容区里的焦点清掉(真机日志:点到输入框 63 毫秒后失焦),
    // 接着一按键默认焦点就跑到页签按钮上,输入的数字全丢。
    // 键盘没弹出来(比如外接键盘)的话过一会儿再把状态行放回去。
    void hide_status_row_for_keyboard(){
        bottom_row.removeCallbacks(restore_status_row);
        bottom_row.setVisibility(View.GONE);
        bottom_row.postDelayed(restore_status_row,400);
    }

    // 键盘把窗口压矮了(short_window)或者放开了:收起/放回底部状态行;
    // 刚压矮时等重新布局完,把左栏滚到有焦点的输入框上。
    // 滚动位置自己算:不能用 requestChildFocus / requestFocus 这类接口,参数不对会清掉子树的焦点。
    void apply_window_height(boolean short_window){
        bottom_row.removeCallbacks(restore_status_row);
        bottom_row.setVisibility(short_window?View.GONE:View.VISIBLE);
        if(!short_window) return;
        final View root=bottom_row.getRootView();
        root.getViewTreeObserver().addOnGlobalLayoutListener(new ViewTreeObserver.OnGlobalLayoutListener(){
            @Override
            public void onGlobalLayout(){
                root.getViewTreeObserver().removeOnGlobalLayoutListener(this);
                if(closed||!last_short) return;
                ScrollView pane=tab_cheats?cheats_controls:search_controls;
                View focused=pane.findFocus();
                if(focused==null) return;
                Rect r=new Rect();
                focused.getDrawingRect(r);
                pane.offsetDescendantRectToMyCoords(focused, r);
                pane.scrollTo(0, Math.max(0, r.top - dp(4)));
            }
        });
    }

    void build_search_page(){
        // 条件 + 按钮。窗口矮的时候(横屏又弹出键盘)整栏可以滚。
        search_controls=new ScrollView(act);
        LinearLayout controls=column();
        controls.setPadding(0,dp(2),dp(6),dp(2));
        search_controls.addView(controls);

        LinearLayout r=row();
        type_spinner=spinner(R.array.cheat_types,Emulator.CHEAT_TYPE_U32);
        aligned_check=check(R.string.cheat_aligned,true);
        r.addView(type_spinner,new LinearLayout.LayoutParams(0,dp(44),1f));
        r.addView(aligned_check,wrap());
        controls.addView(r);

        r=row();
        op_spinner=spinner(R.array.cheat_ops,Emulator.CHEAT_OP_EQUAL);
        r.addView(op_spinner,new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,dp(44)));
        controls.addView(r);

        r=row();
        value_edit=edit(R.string.cheat_value);
        value2_edit=edit(R.string.cheat_value_and);
        r.addView(value_edit,new LinearLayout.LayoutParams(0,dp(44),1f));
        r.addView(value2_edit,new LinearLayout.LayoutParams(0,dp(44),1f));
        controls.addView(r);

        r=row();
        range_from_edit=edit(R.string.cheat_range_from);
        range_to_edit=edit(R.string.cheat_range_to);
        r.addView(range_from_edit,new LinearLayout.LayoutParams(0,dp(44),1f));
        r.addView(range_to_edit,new LinearLayout.LayoutParams(0,dp(44),1f));
        controls.addView(r);

        r=row();
        new_button=button(R.string.cheat_new_search,v->run_search(true));
        next_button=button(R.string.cheat_next_search,v->run_search(false));
        reset_button=button(R.string.cheat_reset,v->reset_search());
        r.addView(new_button,new LinearLayout.LayoutParams(0,dp(48),1.2f));
        r.addView(next_button,new LinearLayout.LayoutParams(0,dp(48),1.2f));
        r.addView(reset_button,new LinearLayout.LayoutParams(0,dp(48),0.8f));
        controls.addView(r);

        // 翻页 + 结果列表:占满剩下的地方,自己滚。
        search_results=column();
        search_results.setPadding(dp(4),dp(2),0,0);
        r=row();
        prev_button=button(R.string.cheat_prev,v->{ page_no--; refresh_results(); results_list.setSelection(0); });
        next_page_button=button(R.string.cheat_page_next,v->{ page_no++; refresh_results(); results_list.setSelection(0); });
        page_view=new TextView(act);
        page_view.setGravity(Gravity.CENTER);
        r.addView(prev_button,wrap());
        r.addView(page_view,new LinearLayout.LayoutParams(0,dp(40),1f));
        r.addView(next_page_button,wrap());
        search_results.addView(r);

        TextView col_header=new TextView(act);
        col_header.setTypeface(Typeface.MONOSPACE);
        col_header.setTextSize(12);
        col_header.setAlpha(0.75f);
        col_header.setPadding(dp(12),dp(2),dp(12),dp(2));
        col_header.setText(R.string.cheat_col_header);
        search_results.addView(col_header,new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,ViewGroup.LayoutParams.WRAP_CONTENT));
        results_list=new ListView(act);
        results_list.setAdapter(results_adapter);
        results_list.setOnItemClickListener(new AdapterView.OnItemClickListener(){
            @Override
            public void onItemClick(AdapterView<?> p,View v,int position,long id){
                if(position>=0&&position<results.size()) show_result_options(results.get(position));
            }
        });
        watch_scrolling(results_list,false);
        search_results.addView(results_list,new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,0,1f));

        // 搜索开始后类型/对齐由引擎固定;用户改了就等于重新开始。
        type_spinner.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener(){
            @Override
            public void onItemSelected(AdapterView<?> p,View v,int position,long id){
                if(searching||syncing) return;
                if(session_active&&position!=session_type) reset_search();
                update_controls();
            }
            @Override
            public void onNothingSelected(AdapterView<?> p){}
        });
        op_spinner.setOnItemSelectedListener(new AdapterView.OnItemSelectedListener(){
            @Override
            public void onItemSelected(AdapterView<?> p,View v,int position,long id){
                update_controls();
            }
            @Override
            public void onNothingSelected(AdapterView<?> p){}
        });
        aligned_check.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener(){
            @Override
            public void onCheckedChanged(CompoundButton b,boolean checked){
                if(searching||syncing||!session_active) return;
                reset_search();
            }
        });
    }

    void build_cheats_page(){
        cheats_controls=new ScrollView(act);
        LinearLayout controls=column();
        controls.setPadding(0,dp(2),dp(6),dp(2));
        cheats_controls.addView(controls);

        LinearLayout r=row();
        Button add=button(R.string.cheat_add,v->show_edit(null));
        Button remove_all=button(R.string.cheat_remove_all,v->confirm_remove_all());
        r.addView(add,new LinearLayout.LayoutParams(0,dp(48),1f));
        r.addView(remove_all,new LinearLayout.LayoutParams(0,dp(48),1f));
        controls.addView(r);

        summary_view=new TextView(act);
        summary_view.setPadding(dp(4),dp(6),dp(4),dp(2));
        controls.addView(summary_view,new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,ViewGroup.LayoutParams.WRAP_CONTENT));
        cheats_list_pane=column();
        cheats_list_pane.setPadding(dp(4),dp(2),0,0);
        cheats_list=new ListView(act);
        cheats_list.setAdapter(cheats_adapter);
        watch_scrolling(cheats_list,true);
        cheats_list_pane.addView(cheats_list,new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,0,1f));
    }

    // 横屏:左右两栏(条件/按钮 | 列表);竖屏:上下排。旋转时重新摆。
    void layout_pages(){
        boolean landscape=is_landscape();
        last_landscape=landscape;
        int match=ViewGroup.LayoutParams.MATCH_PARENT;
        page_host.removeAllViews();
        page_host.setOrientation(landscape?LinearLayout.HORIZONTAL:LinearLayout.VERTICAL);
        if(landscape){
            page_host.addView(search_controls,new LinearLayout.LayoutParams(0,match,0.44f));
            if(search_divider==null) search_divider=divider(true);
            page_host.addView(search_divider);
            page_host.addView(search_results,new LinearLayout.LayoutParams(0,match,0.56f));
            page_host.addView(cheats_controls,new LinearLayout.LayoutParams(0,match,0.38f));
            if(cheats_divider==null) cheats_divider=divider(true);
            page_host.addView(cheats_divider);
            page_host.addView(cheats_list_pane,new LinearLayout.LayoutParams(0,match,0.62f));
        }else{
            page_host.addView(search_controls,new LinearLayout.LayoutParams(match,
                    ViewGroup.LayoutParams.WRAP_CONTENT));
            page_host.addView(search_results,new LinearLayout.LayoutParams(match,0,1f));
            page_host.addView(cheats_controls,new LinearLayout.LayoutParams(match,
                    ViewGroup.LayoutParams.WRAP_CONTENT));
            page_host.addView(cheats_list_pane,new LinearLayout.LayoutParams(match,0,1f));
        }
    }

    boolean is_landscape(){
        return act.getResources().getConfiguration().orientation==Configuration.ORIENTATION_LANDSCAPE;
    }

    // 列表在手指拖着/惯性滑动时不刷新内容(刷新会打断滑动)。
    void watch_scrolling(ListView list, final boolean cheats){
        list.setOnScrollListener(new AbsListView.OnScrollListener(){
            @Override
            public void onScrollStateChanged(AbsListView view,int state){
                boolean scrolling=state!=AbsListView.OnScrollListener.SCROLL_STATE_IDLE;
                if(cheats) cheats_scrolling=scrolling;
                else results_scrolling=scrolling;
            }
            @Override
            public void onScroll(AbsListView view,int first,int visible,int total){}
        });
        list.setOnTouchListener(new View.OnTouchListener(){
            @Override
            public boolean onTouch(View v, MotionEvent event){
                // 抬起那一下 ListView 自己就处理了点击,和这里同一个消息,刷新插不进来。
                boolean touched=event.getActionMasked()!=MotionEvent.ACTION_UP
                        &&event.getActionMasked()!=MotionEvent.ACTION_CANCEL;
                if(cheats) cheats_touched=touched;
                else results_touched=touched;
                return false;
            }
        });
    }

    // ------------------------------------------------------------------
    // 页签 / 刷新
    // ------------------------------------------------------------------

    // 当前游戏:名字 + 标题 ID。
    String game_label(){
        String title=null;
        try{ title=Emulator.get.cheat_title(); }catch(Throwable ignored){}
        if(title==null) return act.getString(R.string.cheat_no_game);
        String[] parts=title.split("\t");
        return parts[parts.length-1]+"  ("+parts[0]+")";
    }

    // 只管显示/隐藏,不碰引擎(构造的时候也会调)。
    void apply_visibility(){
        boolean search_visible=!tab_cheats;
        search_controls.setVisibility(search_visible?View.VISIBLE:View.GONE);
        search_results.setVisibility(search_visible?View.VISIBLE:View.GONE);
        cheats_controls.setVisibility(search_visible?View.GONE:View.VISIBLE);
        cheats_list_pane.setVisibility(search_visible?View.GONE:View.VISIBLE);
        if(search_divider!=null) search_divider.setVisibility(search_visible?View.VISIBLE:View.GONE);
        if(cheats_divider!=null) cheats_divider.setVisibility(search_visible?View.GONE:View.VISIBLE);
        // 两个页签都保持可点击,用粗体和透明度区分当前页。
        tab_search_button.setAlpha(search_visible?1f:0.55f);
        tab_search_button.setTypeface(null,search_visible?Typeface.BOLD:Typeface.NORMAL);
        tab_cheats_button.setAlpha(search_visible?0.55f:1f);
        tab_cheats_button.setTypeface(null,search_visible?Typeface.NORMAL:Typeface.BOLD);
        // 底部状态行:搜索页显示搜索状态,金手指页显示操作提示。
        if(tab_cheats){
            status_view.setText(R.string.cheat_row_hint);
            status_view.setTextColor(default_text_color);
        }else{
            status_view.setText(status_text);
            status_view.setTextColor(status_error?0xFFE05050:0xFF58A858);
        }
    }

    void show_tab(boolean cheats_tab){
        tab_cheats=cheats_tab;
        apply_visibility();
        if(cheats_tab) refresh_cheats();
        else refresh_results();
    }

    @Override
    protected void onStart(){
        super.onStart();
        Window w=getWindow();
        if(w!=null){
            // 铺满整个窗口:对话框默认的内边距在横屏下要吃掉一大块高度。
            // 背景按主题的文字颜色选深/浅,盖住下面暂停着的游戏画面,文字才看得清。
            int c=default_text_color;
            boolean light_text=((c>>16)&0xFF)+((c>>8)&0xFF)+(c&0xFF)>=0x180;
            w.setBackgroundDrawable(new ColorDrawable(light_text?0xF0101010:0xF0F2F2F2));
            w.setLayout(ViewGroup.LayoutParams.MATCH_PARENT,ViewGroup.LayoutParams.MATCH_PARENT);
            w.getDecorView().setPadding(0,0,0,0);
            w.setSoftInputMode(WindowManager.LayoutParams.SOFT_INPUT_ADJUST_RESIZE
                    |WindowManager.LayoutParams.SOFT_INPUT_STATE_HIDDEN);
        }
        title_view.setText(game_label());
        sync_session();
        show_tab(false);
        update_controls();
        ui.postDelayed(refresh_run,REFRESH_MS);
    }

    @Override
    protected void onStop(){
        closed=true;
        ui.removeCallbacks(refresh_run);
        super.onStop();
    }

    // 把引擎里现有的搜索会话(上次开着窗口时搜的)同步到控件上。
    void sync_session(){
        if(search_in_flight){
            // 上一个窗口关掉时搜索还没跑完:先别碰引擎的扫描部分(会阻塞界面线程),
            // 等 refresh_values 发现它结束了再接手。
            searching=true;
            set_status(act.getString(R.string.cheat_searching),false);
            return;
        }
        long[] state=safe_scan_state();
        if(state!=null&&state.length>=7&&state[0]!=0){
            session_active=true;
            session_listable=state[4]!=0;
            session_type=(int)state[1];
            page_no=0;
            syncing=true;
            try{
                type_spinner.setSelection(session_type);
                aligned_check.setChecked(state[2]!=0);
            }finally{
                syncing=false;
            }
            set_status(describe_search(0,state),false);
        }else{
            set_status(act.getString(R.string.cheat_hint),false);
        }
    }

    static long[] safe_scan_state(){
        try{ return Emulator.get.cheat_scan_state(); }catch(Throwable ignored){ return null; }
    }

    void refresh_values(){
        if(searching){
            // 接手上一个窗口没跑完的搜索:它结束了就按结果更新界面。
            if(!search_in_flight){
                searching=false;
                finish_search(false,0,safe_scan_state());
            }
            return;
        }
        if(tab_cheats){
            if(!cheats_scrolling&&!cheats_touched) refresh_cheats();
        }else{
            if(!results_scrolling&&!results_touched) refresh_results();
        }
    }

    // ------------------------------------------------------------------
    // 搜索
    // ------------------------------------------------------------------

    static boolean op_needs_value(int op){
        return op!=Emulator.CHEAT_OP_CHANGED&&op!=Emulator.CHEAT_OP_UNCHANGED
                &&op!=Emulator.CHEAT_OP_INCREASED&&op!=Emulator.CHEAT_OP_DECREASED
                &&op!=Emulator.CHEAT_OP_UNKNOWN;
    }

    // 解析输入框里的数值;不合法时在输入框上提示并返回 null。
    Long parse_value(int type, EditText field){
        Long value=Emulator.get.cheat_parse_value(type,field.getText().toString());
        if(value==null){
            field.setError(act.getString(R.string.cheat_invalid_value));
            field.requestFocus();
        }
        return value;
    }

    // 十六进制地址(可以带 0x);不合法返回 -1。
    static long parse_hex(String text){
        String t=text.trim();
        if(t.length()>2&&t.substring(0,2).equalsIgnoreCase("0x")) t=t.substring(2);
        if(t.isEmpty()) return -1;
        try{
            long v=Long.parseLong(t,16);
            return v>0xFFFFFFFFL?-1:v;
        }catch(NumberFormatException e){
            return -1;
        }
    }

    void toast(String text){
        Toast.makeText(act,text,Toast.LENGTH_SHORT).show();
    }

    // 搜索状态(底部状态行):出错红色,其余绿色。
    void set_status(String text, boolean error){
        status_text=text==null?"":text;
        status_error=error;
        if(tab_cheats) return;
        status_view.setText(status_text);
        status_view.setTextColor(status_error?0xFFE05050:0xFF58A858);
    }

    void update_controls(){
        if(closed) return;
        int op=op_spinner.getSelectedItemPosition();
        if(op<0) op=0;
        value2_edit.setVisibility(op==Emulator.CHEAT_OP_BETWEEN?View.VISIBLE:View.GONE);
        // 地址范围只对新搜索有意义。
        int range_visibility=session_active?View.GONE:View.VISIBLE;
        range_from_edit.setVisibility(range_visibility);
        range_to_edit.setVisibility(range_visibility);
        boolean busy=searching;
        new_button.setEnabled(!busy);
        next_button.setEnabled(!busy&&session_active);
        reset_button.setEnabled(!busy&&session_active);
        boolean pageable=!busy&&session_active&&session_listable&&pages>1;
        prev_button.setEnabled(pageable&&page_no>0);
        next_page_button.setEnabled(pageable&&page_no<pages-1);
    }

    void reset_search(){
        if(searching) return;
        Emulator.get.cheat_reset_search();
        session_active=false;
        session_listable=false;
        results.clear();
        page_no=0;
        pages=1;
        set_status(act.getString(R.string.cheat_hint),false);
        page_view.setText("");
        results_adapter.notifyDataSetChanged();
        update_controls();
    }

    void run_search(final boolean first){
        if(searching) return;
        final int type=Math.max(0,type_spinner.getSelectedItemPosition());
        final int op=Math.max(0,op_spinner.getSelectedItemPosition());
        final boolean aligned=aligned_check.isChecked();
        long value=0, value2=0;
        if(op_needs_value(op)){
            Long parsed=parse_value(type,value_edit);
            if(parsed==null) return;
            value=parsed;
            if(op==Emulator.CHEAT_OP_BETWEEN){
                parsed=parse_value(type,value2_edit);
                if(parsed==null) return;
                value2=parsed;
            }
        }
        long from=0, to=0;
        if(first){
            String from_text=range_from_edit.getText().toString().trim();
            String to_text=range_to_edit.getText().toString().trim();
            if(!from_text.isEmpty()){
                from=parse_hex(from_text);
                if(from<0){
                    range_from_edit.setError(act.getString(R.string.cheat_invalid_address));
                    return;
                }
            }
            if(!to_text.isEmpty()){
                to=parse_hex(to_text);
                if(to<0){
                    range_to_edit.setError(act.getString(R.string.cheat_invalid_address));
                    return;
                }
            }
            if(to!=0&&from>=to){
                set_status(act.getString(R.string.cheat_invalid_range),true);
                return;
            }
        }
        final long f_value=value, f_value2=value2, f_from=from, f_to=to;

        searching=true;
        search_in_flight=true;
        final int gen=++generation;
        last_op_unknown=(op==Emulator.CHEAT_OP_UNKNOWN);
        set_status(act.getString(R.string.cheat_searching),false);
        update_controls();
        final Emulator emu=Emulator.get;
        new Thread(new Runnable(){
            @Override
            public void run(){
                final int status=first
                        ?emu.cheat_first_search(type,op,aligned,f_value,f_value2,f_from,f_to)
                        :emu.cheat_next_search(op,f_value,f_value2);
                final long[] state=emu.cheat_scan_state();
                ui.post(new Runnable(){
                    @Override
                    public void run(){
                        search_in_flight=false;
                        if(closed||gen!=generation) return;
                        searching=false;
                        finish_search(first,status,state);
                    }
                });
            }
        },"cheat search").start();
    }

    void finish_search(boolean first, int status, long[] state){
        if(first) page_no=0;
        if(status==0&&state!=null&&state.length>=7){
            session_active=state[0]!=0;
            session_listable=state[4]!=0;
            session_type=(int)state[1];
        }
        set_status(describe_search(status,state),status!=0);
        refresh_results();
    }

    String describe_search(int status, long[] state){
        if(status==1) return act.getString(R.string.cheat_no_game);
        if(status==2) return act.getString(R.string.cheat_no_search);
        if(status==3) return act.getString(R.string.cheat_invalid_search);
        if(status==4) return act.getString(R.string.cheat_need_history);
        if(state==null||state.length<7||state[0]==0) return "";
        long count=state[3];
        boolean listable=state[4]!=0, history=state[5]!=0;
        String count_text=String.format(Locale.US,"%,d",count);
        if(last_op_unknown){
            return act.getString(history?R.string.cheat_unknown_hint
                    :R.string.cheat_unknown_no_history);
        }
        if(count==0) return act.getString(R.string.cheat_no_results);
        if(!listable){
            return act.getString(history?R.string.cheat_too_many
                    :R.string.cheat_too_many_no_history,count_text);
        }
        return act.getString(R.string.cheat_results,count_text,state[6]);
    }

    void refresh_results(){
        if(closed||searching) return;
        Emulator emu=Emulator.get;
        long[] state=emu.cheat_scan_state();
        boolean active=state!=null&&state[0]!=0;
        boolean listable=active&&state[4]!=0;
        long count=active?state[3]:0;
        pages=Math.max(1,(count+PAGE_SIZE-1)/PAGE_SIZE);
        if(page_no>=pages) page_no=pages-1;
        if(page_no<0) page_no=0;
        List<Result> fresh=new ArrayList<>();
        if(listable){
            String[] lines=emu.cheat_get_results(page_no*PAGE_SIZE,PAGE_SIZE,hex_check.isChecked());
            if(lines!=null){
                for(String line:lines){
                    String[] f=line.split("\t",-1);
                    if(f.length<3) continue;
                    Result r=new Result();
                    r.address=parse_hex(f[0]);
                    r.previous=f[1];
                    r.now=f[2];
                    r.readable=!f[2].equals("-");
                    fresh.add(r);
                }
            }
        }
        page_view.setText(act.getString(R.string.cheat_page,page_no+1,pages));
        // 内容没变就不动列表。窗口开着时游戏是暂停的,值基本不变;每隔不到一秒无脑 notify
        // 会让列表一直重排,撞上的点击被吞掉,uiautomator 之类也等不到空闲状态。
        if(!same_results(results,fresh)){
            results.clear();
            results.addAll(fresh);
            results_adapter.notifyDataSetChanged();
        }
        update_controls();
    }

    static boolean same_results(List<Result> a, List<Result> b){
        if(a.size()!=b.size()) return false;
        for(int i=0;i<a.size();i++){
            Result x=a.get(i), y=b.get(i);
            if(x.address!=y.address||x.readable!=y.readable
                    ||!x.previous.equals(y.previous)||!x.now.equals(y.now)) return false;
        }
        return true;
    }

    void refresh_cheats(){
        if(closed) return;
        Emulator emu=Emulator.get;
        List<Cheat> fresh=new ArrayList<>();
        String[] lines=emu.cheat_list(hex_check.isChecked());
        if(lines!=null){
            for(String line:lines){
                String[] f=line.split("\t",-1);
                if(f.length<8) continue;
                try{
                    Cheat c=new Cheat();
                    c.id=Integer.parseInt(f[0]);
                    c.name=f[1];
                    c.address=parse_hex(f[2]);
                    c.type=Integer.parseInt(f[3]);
                    c.value_text=f[4];
                    c.enabled=f[5].equals("1");
                    c.frozen=f[6].equals("1");
                    c.now_text=f[7];
                    fresh.add(c);
                }catch(NumberFormatException ignored){}
            }
        }
        summary_view.setText(game_label()+"\n"+(fresh.isEmpty()
                ?act.getString(R.string.cheat_none)
                :act.getString(R.string.cheat_summary,fresh.size())));
        // 同 refresh_results:没变就不重排。
        if(!same_cheats(cheats,fresh)){
            cheats.clear();
            cheats.addAll(fresh);
            cheats_adapter.notifyDataSetChanged();
        }
    }

    static boolean same_cheats(List<Cheat> a, List<Cheat> b){
        if(a.size()!=b.size()) return false;
        for(int i=0;i<a.size();i++){
            Cheat x=a.get(i), y=b.get(i);
            if(x.id!=y.id||x.address!=y.address||x.type!=y.type
                    ||x.enabled!=y.enabled||x.frozen!=y.frozen
                    ||!x.name.equals(y.name)||!x.value_text.equals(y.value_text)
                    ||!x.now_text.equals(y.now_text)) return false;
        }
        return true;
    }

    final class ResultAdapter extends BaseAdapter{
        @Override
        public int getCount(){ return results.size(); }
        @Override
        public Object getItem(int position){ return results.get(position); }
        @Override
        public long getItemId(int position){ return results.get(position).address; }
        @Override
        public View getView(int position, View convert, ViewGroup parent){
            TextView view;
            if(convert instanceof TextView){
                view=(TextView)convert;
            }else{
                view=new TextView(act);
                view.setTypeface(Typeface.MONOSPACE);
                view.setTextSize(15);
                view.setPadding(dp(12),dp(9),dp(12),dp(9));
            }
            Result r=results.get(position);
            boolean changed=r.readable&&!r.now.equals(r.previous);
            view.setText(String.format(Locale.US,"%08X    %s  \u2192  %s",
                    r.address,r.previous,r.now));
            view.setTextColor(changed?CHANGED_COLOR:default_text_color);
            return view;
        }
    }

    final class CheatAdapter extends BaseAdapter{
        @Override
        public int getCount(){ return cheats.size(); }
        @Override
        public Object getItem(int position){ return cheats.get(position); }
        @Override
        public long getItemId(int position){ return cheats.get(position).id; }
        @Override
        public View getView(int position, View convert, ViewGroup parent){
            // 行里带着各自的监听器,列表又短,不复用。
            final Cheat c=cheats.get(position);
            LinearLayout row_view=row();
            row_view.setPadding(dp(4),dp(2),dp(4),dp(2));

            CheckBox on=new CheckBox(act);
            on.setText(R.string.cheat_enabled);
            on.setChecked(c.enabled);
            on.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener(){
                @Override
                public void onCheckedChanged(CompoundButton b,boolean checked){
                    if(checked==c.enabled) return;
                    if(Emulator.get.cheat_set_enabled(c.id,checked)) c.enabled=checked;
                }
            });

            TextView text=new TextView(act);
            text.setText(c.name+"\n"+String.format(Locale.US,"%08X",c.address)
                    +"   "+c.value_text+"      "
                    +act.getString(R.string.cheat_now,c.now_text));
            text.setPadding(dp(8),0,dp(8),0);
            text.setOnClickListener(new View.OnClickListener(){
                @Override
                public void onClick(View v){ show_edit(c); }
            });
            text.setOnLongClickListener(new View.OnLongClickListener(){
                @Override
                public boolean onLongClick(View v){
                    confirm_delete(c);
                    return true;
                }
            });

            CheckBox freeze=new CheckBox(act);
            freeze.setText(R.string.cheat_freeze);
            freeze.setChecked(c.frozen);
            freeze.setOnCheckedChangeListener(new CompoundButton.OnCheckedChangeListener(){
                @Override
                public void onCheckedChanged(CompoundButton b,boolean checked){
                    if(checked==c.frozen) return;
                    if(Emulator.get.cheat_set_frozen(c.id,checked)) c.frozen=checked;
                }
            });

            row_view.addView(on,wrap());
            row_view.addView(text,new LinearLayout.LayoutParams(
                    0,ViewGroup.LayoutParams.WRAP_CONTENT,1f));
            row_view.addView(freeze,wrap());
            return row_view;
        }
    }

    // ------------------------------------------------------------------
    // 金手指表的增删改
    // ------------------------------------------------------------------

    void show_result_options(final Result r){
        new AlertDialog.Builder(act)
                .setItems(new CharSequence[]{
                        act.getString(R.string.cheat_result_add),
                        act.getString(R.string.cheat_result_write)},new DialogInterface.OnClickListener(){
                    @Override
                    public void onClick(DialogInterface di,int which){
                        if(which==0) add_result(r);
                        else show_write(r);
                    }
                }).show();
    }

    // 把一个搜索结果加进金手指表(默认启用 + 锁定),值取地址上现在的。
    void add_result(Result r){
        int type=session_type;
        Long current=Emulator.get.cheat_read_value(r.address,type);
        if(current==null){
            toast(act.getString(R.string.cheat_write_failed));
            return;
        }
        String name=String.format(Locale.US,"%08X",r.address);
        if(Emulator.get.cheat_add(name,r.address,type,current,true,true)!=0){
            toast(act.getString(R.string.cheat_added,name));
            if(tab_cheats) refresh_cheats();
        }else{
            toast(act.getString(R.string.cheat_no_game));
        }
    }

    // 表单包一层滚动:横屏时窗口矮,再弹出键盘就放不下了。
    ScrollView scroll(View form){
        ScrollView sc=new ScrollView(act);
        sc.addView(form,new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT,ViewGroup.LayoutParams.WRAP_CONTENT));
        return sc;
    }

    // 往一个地址写一个值(不进金手指表)。
    void show_write(final Result r){
        final LinearLayout form=column();
        form.setPadding(dp(20),dp(4),dp(20),0);
        final EditText value=edit(R.string.cheat_value);
        value.setText(r.readable?r.now:"");
        form.addView(value);
        final AlertDialog d=new AlertDialog.Builder(act)
                .setTitle(String.format(Locale.US,"%08X",r.address))
                .setView(scroll(form))
                .setPositiveButton(android.R.string.ok,null)
                .setNegativeButton(android.R.string.cancel,null)
                .create();
        d.setOnShowListener(new DialogInterface.OnShowListener(){
            @Override
            public void onShow(DialogInterface di){
                d.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(new View.OnClickListener(){
                    @Override
                    public void onClick(View v){
                        Long parsed=parse_value(session_type,value);
                        if(parsed==null) return;
                        boolean ok=Emulator.get.cheat_write_value(r.address,session_type,parsed);
                        toast(act.getString(ok?R.string.cheat_written:R.string.cheat_write_failed));
                        if(ok) d.dismiss();
                    }
                });
            }
        });
        d.show();
    }

    // 添加(existing == null)或修改一条金手指。
    void show_edit(final Cheat existing){
        LinearLayout form=column();
        form.setPadding(dp(20),dp(4),dp(20),0);
        final EditText name=edit(R.string.cheat_name);
        final EditText address=edit(R.string.cheat_address);
        address.setInputType(InputType.TYPE_CLASS_TEXT|InputType.TYPE_TEXT_FLAG_CAP_CHARACTERS);
        final Spinner type=spinner(R.array.cheat_types,
                existing!=null?existing.type:(session_active?session_type:Emulator.CHEAT_TYPE_U32));
        final EditText value=edit(R.string.cheat_value);
        final CheckBox enabled=check(R.string.cheat_enabled,existing==null||existing.enabled);
        final CheckBox freeze=check(R.string.cheat_freeze,existing==null||existing.frozen);
        if(existing!=null){
            name.setText(existing.name);
            address.setText(String.format(Locale.US,"%08X",existing.address));
            value.setText(existing.value_text);
        }
        form.addView(name);
        form.addView(address);
        form.addView(type);
        form.addView(value);
        form.addView(enabled);
        form.addView(freeze);
        TextView hint=new TextView(act);
        hint.setText(R.string.cheat_freeze_hint);
        hint.setTextSize(12);
        form.addView(hint);

        final AlertDialog d=new AlertDialog.Builder(act)
                .setTitle(existing!=null?R.string.cheat_edit:R.string.cheat_add)
                .setView(scroll(form))
                .setPositiveButton(android.R.string.ok,null)
                .setNegativeButton(android.R.string.cancel,null)
                .create();
        d.setOnShowListener(new DialogInterface.OnShowListener(){
            @Override
            public void onShow(DialogInterface di){
                d.getButton(AlertDialog.BUTTON_POSITIVE).setOnClickListener(new View.OnClickListener(){
                    @Override
                    public void onClick(View v){
                        int selected=Math.max(0,type.getSelectedItemPosition());
                        String name_text=name.getText().toString().trim();
                        long addr=parse_hex(address.getText().toString());
                        if(addr<0){
                            address.setError(act.getString(R.string.cheat_invalid_address));
                            return;
                        }
                        Long parsed=parse_value(selected,value);
                        if(parsed==null) return;
                        boolean ok;
                        if(existing!=null){
                            ok=Emulator.get.cheat_update(existing.id,name_text,addr,selected,
                                    parsed,enabled.isChecked(),freeze.isChecked());
                        }else{
                            String entry_name=name_text.isEmpty()
                                    ?String.format(Locale.US,"%08X",addr):name_text;
                            ok=Emulator.get.cheat_add(entry_name,addr,selected,parsed,
                                    enabled.isChecked(),freeze.isChecked())!=0;
                        }
                        if(!ok){
                            toast(act.getString(R.string.cheat_no_game));
                            return;
                        }
                        d.dismiss();
                        refresh_cheats();
                    }
                });
            }
        });
        d.show();
    }

    void confirm_delete(final Cheat c){
        new AlertDialog.Builder(act)
                .setMessage(act.getString(R.string.cheat_delete_confirm,c.name))
                .setPositiveButton(android.R.string.ok,new DialogInterface.OnClickListener(){
                    @Override
                    public void onClick(DialogInterface di,int which){
                        Emulator.get.cheat_remove(c.id);
                        refresh_cheats();
                    }
                })
                .setNegativeButton(android.R.string.cancel,null)
                .show();
    }

    void confirm_remove_all(){
        if(cheats.isEmpty()) return;
        new AlertDialog.Builder(act)
                .setMessage(R.string.cheat_remove_all_confirm)
                .setPositiveButton(android.R.string.ok,new DialogInterface.OnClickListener(){
                    @Override
                    public void onClick(DialogInterface di,int which){
                        Emulator.get.cheat_remove_all();
                        refresh_cheats();
                    }
                })
                .setNegativeButton(android.R.string.cancel,null)
                .show();
    }
}
