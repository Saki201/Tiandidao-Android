package org.tiandidao.android;
import android.os.Bundle;
import android.view.ViewGroup;
import android.media.AudioManager;
import android.app.AlertDialog;
import android.content.DialogInterface;
import android.widget.LinearLayout;
import android.widget.TextView;
import android.widget.SeekBar;
import android.widget.Button;
import android.widget.ScrollView;
import android.widget.Toast;
import java.util.ArrayList;
import org.libsdl.app.SDLActivity;

public final class GameActivity extends SDLActivity {
    private TouchControls controls;
    private boolean editingBack;
    static native void touchKey(int scan,boolean down);
    static native void touchKeys(int[] pressed,int[] released);
    static native void clearTouch();
    private static native int e32KeyForScan(int scan);
    static native void setFilter(int mode);
    static native void setRenderScale(int scale);
    static native void setAspect(int mode);
    static native String renderInfo();
    static native boolean usesSoftwareCore();
    protected String[] getLibraries(){return new String[]{"SDL3","main"};}
    protected String[] getArguments(){
        int mode=e32RenderMode();
        return new String[]{getFilesDir().getAbsolutePath(),mode==1?"--e32-native":mode==2?"--e32-ssaa":"--e32-original"};
    }
    private int e32RenderMode(){
        int mode=getPreferences(0).getInt("e32RenderMode",0);
        return mode>=0&&mode<=2?mode:0;
    }
    protected void onCreate(Bundle state){
        super.onCreate(state);
        setVolumeControlStream(AudioManager.STREAM_MUSIC);
        setFilter(getPreferences(0).getInt("filter",0));
        setRenderScale(getPreferences(0).getInt("renderScale",1));
        setAspect(getPreferences(0).getInt("aspect",0));
        if(mLayout!=null){
            // 首次测量 SDL Surface 前进入全屏，以实际画面区计算渲染分辨率。
            SDLActivity.setWindowStyle(true);
            controls=new TouchControls(this);
            mLayout.addView(controls,new ViewGroup.LayoutParams(-1,-1));
        }
    }
    void showDisplaySettings(){
        if(controls!=null)controls.releaseAll();
        if(usesSoftwareCore()){
            new AlertDialog.Builder(this).setTitle("游戏设置").setItems(new String[]{"内部渲染分辨率","当前画布信息","虚拟按键调节"},new DialogInterface.OnClickListener(){
                public void onClick(DialogInterface dialog,int which){
                    if(which==0)showResolution();
                    else if(which==1)new AlertDialog.Builder(GameActivity.this).setTitle("原程序画面").setMessage(renderInfo()+"\n按原始 4:3 比例居中显示").setPositiveButton("关闭",null).show();
                    else showTouchSettings();
                }
            }).setNegativeButton("关闭",null).show();
            return;
        }
        new AlertDialog.Builder(this).setTitle("游戏设置").setItems(new String[]{"内部渲染分辨率","画面滤镜","画面比例","虚拟按键调节"},new DialogInterface.OnClickListener(){
            public void onClick(DialogInterface dialog,int which){if(which==0)showResolution();else if(which==1)showFilters();else if(which==2)showAspect();else showTouchSettings();}
        }).setNegativeButton("关闭",null).show();
    }
    private void showTouchSettings(){
        if(controls==null)return;
        controls.releaseAll();
        LinearLayout box=new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        int pad=(int)(24*getResources().getDisplayMetrics().density);
        box.setPadding(pad,0,pad,0);

        TextView hint=new TextView(this);
        hint.setText("可逐个添加或删除 T9 数字键、*、#、方向键和动作键，也可拖动调整位置。键位布局会自动保存，不需要使用整套预设键盘。");
        box.addView(hint);
        final TextView alphaText=new TextView(this);
        alphaText.setText("不透明度："+(int)(controls.controlOpacity()*100)+"%");
        box.addView(alphaText);
        SeekBar alpha=new SeekBar(this);
        alpha.setMax(90);
        alpha.setProgress((int)(controls.controlOpacity()*100)-10);
        box.addView(alpha);
        alpha.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener(){
            public void onProgressChanged(SeekBar bar,int value,boolean user){
                if(user){
                    controls.setControlOpacity((value+10)/100f);
                    alphaText.setText("不透明度："+(value+10)+"%");
                }
            }
            public void onStartTrackingTouch(SeekBar bar){}
            public void onStopTrackingTouch(SeekBar bar){}
        });
        final TextView sizeText=new TextView(this);
        sizeText.setText("大小："+(int)(controls.controlSize()*100)+"%");
        box.addView(sizeText);
        SeekBar size=new SeekBar(this);
        size.setMax(110);
        size.setProgress((int)(controls.controlSize()*100)-50);
        box.addView(size);
        size.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener(){
            public void onProgressChanged(SeekBar bar,int value,boolean user){
                if(user){
                    controls.setControlSize((value+50)/100f);
                    sizeText.setText("大小："+(value+50)+"%");
                }
            }
            public void onStartTrackingTouch(SeekBar bar){}
            public void onStopTrackingTouch(SeekBar bar){}
        });

        LinearLayout actions=new LinearLayout(this);
        Button add=new Button(this);
        add.setText("添加按键");
        actions.addView(add,new LinearLayout.LayoutParams(0,ViewGroup.LayoutParams.WRAP_CONTENT,1));
        Button delete=new Button(this);
        delete.setText("删除按键");
        actions.addView(delete,new LinearLayout.LayoutParams(0,ViewGroup.LayoutParams.WRAP_CONTENT,1));
        box.addView(actions);
        Button buttonSize=new Button(this);
        buttonSize.setText("单个按键大小");
        box.addView(buttonSize);
        Button t9=new Button(this);
        t9.setText("添加完整 12 键 T9");
        box.addView(t9);
        final Button joystick=new Button(this);
        joystick.setText(controls.joystickVisible()?"隐藏摇杆":"显示摇杆");
        box.addView(joystick);

        // 管理项目可滚动，横屏和较大系统字体下仍能访问全部入口。
        ScrollView scroll=new ScrollView(this);
        scroll.addView(box);
        final AlertDialog dialog=new AlertDialog.Builder(this).setTitle("虚拟按键调节")
                .setView(scroll)
                .setPositiveButton("编辑布局",new DialogInterface.OnClickListener(){
                    public void onClick(DialogInterface item,int which){controls.editPositions();}
                })
                .setNeutralButton("恢复默认",new DialogInterface.OnClickListener(){
                    public void onClick(DialogInterface item,int which){controls.resetLayout();}
                })
                .setNegativeButton("完成",null).create();
        add.setOnClickListener(new android.view.View.OnClickListener(){
            public void onClick(android.view.View view){dialog.dismiss();showAddKeyDialog();}
        });
        delete.setOnClickListener(new android.view.View.OnClickListener(){
            public void onClick(android.view.View view){dialog.dismiss();showDeleteKeyDialog();}
        });
        buttonSize.setOnClickListener(new android.view.View.OnClickListener(){
            public void onClick(android.view.View view){dialog.dismiss();showButtonSizeDialog();}
        });
        t9.setOnClickListener(new android.view.View.OnClickListener(){
            public void onClick(android.view.View view){dialog.dismiss();controls.addT9Grid();}
        });
        joystick.setOnClickListener(new android.view.View.OnClickListener(){
            public void onClick(android.view.View view){
                controls.setJoystickVisible(!controls.joystickVisible());
                joystick.setText(controls.joystickVisible()?"隐藏摇杆":"显示摇杆");
            }
        });
        dialog.show();
    }

    void showAddKeyDialog(){
        if(controls==null)return;
        controls.releaseAll();
        String[] choices={
            "逐个添加自定义按键",
            "添加完整 12 键 T9",
            "自定义双键组合",
            controls.joystickVisible()?"摇杆（已显示）":"添加摇杆"
        };
        new AlertDialog.Builder(this).setTitle("添加屏幕按键").setItems(choices,new DialogInterface.OnClickListener(){
            public void onClick(DialogInterface dialog,int which){
                if(which==0)showAddSingleKeyDialog();
                else if(which==1)controls.addT9Grid();
                else if(which==2)showAddComboDialog();
                else {controls.setJoystickVisible(true);controls.editPositions();}
            }
        }).setNegativeButton("取消",null).show();
    }

    private void showAddSingleKeyDialog(){
        if(controls==null)return;
        final String[] keys=controls.keyChoiceNames();
        new AlertDialog.Builder(this).setTitle("选择要添加的按键").setItems(keys,new DialogInterface.OnClickListener(){
            public void onClick(DialogInterface dialog,int which){controls.addKey(which);}
        }).setNegativeButton("取消",null).show();
    }

    private void showAddComboDialog(){
        if(controls==null)return;
        controls.releaseAll();
        final String[] names=controls.keyChoiceNames();
        final int[] scans=controls.keyChoiceScans();
        final int[] originalKeys=new int[scans.length];
        if(usesSoftwareCore()){
            for(int index=0;index<scans.length;index++)originalKeys[index]=e32KeyForScan(scans[index]);
        }
        new AlertDialog.Builder(this).setTitle("选择组合键第一键").setItems(names,new DialogInterface.OnClickListener(){
            public void onClick(DialogInterface dialog,int firstIndex){
                ArrayList<String> secondNames=new ArrayList<>();
                final ArrayList<Integer> secondIndices=new ArrayList<>();
                int firstKey=originalKeys[firstIndex];
                for(int index=0;index<names.length;index++){
                    if(scans[index]==scans[firstIndex] || (firstKey!=0 && firstKey==originalKeys[index]))continue;
                    secondNames.add(names[index]);
                    secondIndices.add(index);
                }
                new AlertDialog.Builder(GameActivity.this).setTitle("选择组合键第二键")
                        .setItems(secondNames.toArray(new String[0]),new DialogInterface.OnClickListener(){
                            public void onClick(DialogInterface dialog,int secondChoice){
                                controls.addComboKey(firstIndex,secondIndices.get(secondChoice));
                            }
                        }).setNegativeButton("取消",null).show();
            }
        }).setNegativeButton("取消",null).show();
    }

    private void showButtonSizeDialog(){
        if(controls==null)return;
        controls.releaseAll();
        final String[] names=controls.buttonSizeNames();
        final String[] ids=controls.buttonIds();
        if(names.length==0){
            Toast.makeText(this,"没有可调整大小的按键，请先添加按键",Toast.LENGTH_LONG).show();
            return;
        }
        new AlertDialog.Builder(this).setTitle("选择要调整大小的按键")
                .setItems(names,new DialogInterface.OnClickListener(){
                    public void onClick(DialogInterface dialog,int which){showOneButtonSizeDialog(ids[which]);}
                }).setNegativeButton("取消",null).show();
    }

    private void showOneButtonSizeDialog(final String buttonId){
        final int initial=Math.round(controls.buttonRadius(buttonId));
        LinearLayout box=new LinearLayout(this);
        box.setOrientation(LinearLayout.VERTICAL);
        final TextView sizeText=new TextView(this);
        sizeText.setText("单键半径："+initial);
        box.addView(sizeText);
        SeekBar radius=new SeekBar(this);
        radius.setMax(TouchControls.MAX_BUTTON_RADIUS-TouchControls.MIN_BUTTON_RADIUS);
        radius.setProgress(initial-TouchControls.MIN_BUTTON_RADIUS);
        box.addView(radius);
        radius.setOnSeekBarChangeListener(new SeekBar.OnSeekBarChangeListener(){
            public void onProgressChanged(SeekBar bar,int progress,boolean user){
                if(user){
                    int value=progress+TouchControls.MIN_BUTTON_RADIUS;
                    controls.setButtonRadius(buttonId,value);
                    sizeText.setText("单键半径："+value);
                }
            }
            public void onStartTrackingTouch(SeekBar bar){}
            public void onStopTrackingTouch(SeekBar bar){}
        });
        new AlertDialog.Builder(this).setTitle("单个按键大小").setView(box)
                .setPositiveButton("完成",null).setNegativeButton("关闭",null).show();
    }

    void showDeleteKeyDialog(){
        if(controls==null)return;
        controls.releaseAll();
        final String[] names=controls.removableNames();
        if(names.length==0){
            Toast.makeText(this,"游戏按键和摇杆已全部移除，仍可通过设置重新添加",Toast.LENGTH_LONG).show();
            return;
        }
        final boolean[] selected=new boolean[names.length];
        new AlertDialog.Builder(this).setTitle("删除游戏按键或摇杆")
                .setMultiChoiceItems(names,selected,new DialogInterface.OnMultiChoiceClickListener(){
                    public void onClick(DialogInterface dialog,int which,boolean checked){selected[which]=checked;}
                })
                .setPositiveButton("删除",new DialogInterface.OnClickListener(){
                    public void onClick(DialogInterface dialog,int which){controls.removeControls(selected);}
                }).setNegativeButton("取消",null).show();
    }
    private void showResolution(){
        final boolean software=usesSoftwareCore();
        String[] options=software
                ?new String[]{"原版（320×240）","高清（屏幕画面区原生分辨率）","2× 超采样（双倍宽高渲染）"}
                :new String[]{"1× 屏幕原生分辨率","2× 超采样（立即生效）"};
        int selected=software?e32RenderMode():getPreferences(0).getInt("renderScale",1)-1;
        new AlertDialog.Builder(this).setTitle("当前内部渲染 "+renderInfo()).setSingleChoiceItems(options,selected,new DialogInterface.OnClickListener(){
            public void onClick(DialogInterface dialog,int which){
                if(software)getPreferences(0).edit().putInt("e32RenderMode",which).apply();
                else {
                    getPreferences(0).edit().putInt("renderScale",which+1).apply();
                    setRenderScale(which+1);
                }
                dialog.dismiss();
                if(software)Toast.makeText(GameActivity.this,"已保存渲染模式，下次启动游戏生效",Toast.LENGTH_LONG).show();
            }
        }).setNegativeButton("关闭",null).show();
    }
    private void showAspect(){
        new AlertDialog.Builder(this).setTitle("画面比例").setSingleChoiceItems(new String[]{"自动适配横屏","16:9","4:3（游戏原始视野）","5:3"},getPreferences(0).getInt("aspect",0),new DialogInterface.OnClickListener(){
            public void onClick(DialogInterface dialog,int which){getPreferences(0).edit().putInt("aspect",which).apply();setAspect(which);dialog.dismiss();}
        }).setNegativeButton("关闭",null).show();
    }
    private void showFilters(){
        new AlertDialog.Builder(this).setTitle("画面滤镜").setSingleChoiceItems(new String[]{"原始画面（最清晰）","xBR 边缘修整","HQ2x 边缘修整","Dot 点阵","扫描线"},getPreferences(0).getInt("filter",0),new DialogInterface.OnClickListener(){
            public void onClick(DialogInterface dialog,int which){setFilter(which);getPreferences(0).edit().putInt("filter",which).apply();dialog.dismiss();}
        }).setNegativeButton("关闭",null).show();
    }
    protected void onPause(){
        if(controls!=null){controls.releaseAll();controls.saveLayout();}
        super.onPause();
    }
    public boolean dispatchKeyEvent(android.view.KeyEvent event){
        if(event.getKeyCode()==android.view.KeyEvent.KEYCODE_BACK){
            if(event.getAction()==android.view.KeyEvent.ACTION_DOWN&&controls!=null&&controls.finishEditing())editingBack=true;
            if(editingBack){if(event.getAction()==android.view.KeyEvent.ACTION_UP)editingBack=false;return true;}
        }
        // 编辑布局时拦截游戏硬件键，系统音量键仍交给原有音量处理。
        if(controls!=null&&controls.isEditing()
                &&event.getKeyCode()!=android.view.KeyEvent.KEYCODE_VOLUME_UP
                &&event.getKeyCode()!=android.view.KeyEvent.KEYCODE_VOLUME_DOWN
                &&event.getKeyCode()!=android.view.KeyEvent.KEYCODE_VOLUME_MUTE)return true;
        return super.dispatchKeyEvent(event);
    }
}
