package org.tiandidao.android;

import android.app.Activity;
import android.os.Bundle;
import android.content.Intent;
import android.content.SharedPreferences;
import android.widget.TextView;
import android.view.Gravity;
import java.io.*;
import java.security.MessageDigest;
import java.nio.charset.StandardCharsets;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import org.json.JSONArray;
import org.json.JSONObject;
import android.system.Os;

/** 校验随包资源并将数据原子更新到应用私有目录。 */
public final class LauncherActivity extends Activity {
    private static final Object INSTALL_LOCK=new Object();
    private TextView status;
    protected void onCreate(Bundle state) {
        super.onCreate(state);
        status=new TextView(this);status.setGravity(Gravity.CENTER);status.setTextColor(0xffeeeeee);
        status.setBackgroundColor(0xff141414);status.setTextSize(20);status.setText("正在校验天地道移植数据…");
        setContentView(status);
        new Thread(new Runnable(){public void run(){
            try {
                synchronized(INSTALL_LOCK){
                    JSONArray files=readManifest().getJSONArray("files");
                    for(int i=0;i<files.length();i++){
                        JSONObject file=files.getJSONObject(i);
                        prepare(file.getString("name"),file.getLong("length"),file.getString("sha256"),file.optBoolean("preserve",false));
                    }
                    migrateDefaultVolume();
                }
                runOnUiThread(new Runnable(){public void run(){startActivity(new Intent(LauncherActivity.this,GameActivity.class).addFlags(Intent.FLAG_ACTIVITY_CLEAR_TOP|Intent.FLAG_ACTIVITY_SINGLE_TOP));finish();}});
            } catch(final Exception e){runOnUiThread(new Runnable(){public void run(){status.setText("游戏数据准备失败\n"+e.getMessage());}});}
        }},"Tiandidao-install").start();
    }
    private JSONObject readManifest() throws Exception {
        try(InputStream in=getAssets().open("game-files.json");ByteArrayOutputStream out=new ByteArrayOutputStream()){
            byte[] block=new byte[4096];int count;
            while((count=in.read(block))!=-1)out.write(block,0,count);
            JSONObject manifest=new JSONObject(new String(out.toByteArray(),StandardCharsets.UTF_8));
            if(manifest.getInt("format")!=1)throw new IOException("资源清单版本不支持");
            return manifest;
        }
    }
    private void migrateDefaultVolume() throws Exception {
        SharedPreferences preferences=getSharedPreferences("compatibility",MODE_PRIVATE);
        if(preferences.getBoolean("defaultVolumeV1",false))return;
        File target=new File(getFilesDir(),"config.sdt");
        if(target.length()==24){
            byte[] configuration=new byte[24];
            try(DataInputStream input=new DataInputStream(new FileInputStream(target))){
                input.readFully(configuration);
            }
            ByteBuffer values=ByteBuffer.wrap(configuration).order(ByteOrder.LITTLE_ENDIAN);
            if(values.getInt(0)==8){
                // 原配置的第 3 档偏小，首次升级改为第 6 档，后续由原声音菜单保存。
                values.putInt(0,64);
                File temporary=new File(getFilesDir(),"config.sdt.volume.tmp");
                try {
                    try(FileOutputStream output=new FileOutputStream(temporary)){
                        output.write(configuration);
                        output.getFD().sync();
                    }
                    Os.rename(temporary.getAbsolutePath(),target.getAbsolutePath());
                } finally {
                    if(temporary.exists())temporary.delete();
                }
            }
        }
        if(!preferences.edit().putBoolean("defaultVolumeV1",true).commit()){
            throw new IOException("默认音量迁移标记保存失败");
        }
    }
    private void prepare(String name,long length,String digest,boolean preserve) throws Exception {
        if(!name.equals("res.spk")&&!name.equals("engine.arm")&&!name.equals("engine.e32")&&!name.equals("config.sdt")&&!name.equals("HellStrikerII.bin"))throw new IOException("资源名称无效");
        File target=new File(getFilesDir(),name);
        if(preserve&&target.isFile())return;
        if(target.length()==length && (digest==null || digest.equals(hash(target))))return;
        File temporary=new File(getFilesDir(),name+".tmp");
        try {
            try(InputStream in=getAssets().open(name);OutputStream out=new FileOutputStream(temporary)){
                byte[] block=new byte[256*1024];int count;while((count=in.read(block))!=-1)out.write(block,0,count);
            }
            if(temporary.length()!=length || !digest.equals(hash(temporary)))throw new IOException(name+" 校验失败");
            Os.rename(temporary.getAbsolutePath(),target.getAbsolutePath());
        } finally {
            if(temporary.exists())temporary.delete();
        }
    }
    private String hash(File file) throws Exception {
        MessageDigest sha=MessageDigest.getInstance("SHA-256");
        try(InputStream in=new FileInputStream(file)){byte[] b=new byte[256*1024];int n;while((n=in.read(b))!=-1)sha.update(b,0,n);}
        StringBuilder result=new StringBuilder();for(byte v:sha.digest())result.append(String.format("%02x",v&255));return result.toString();
    }
}
