package org.tiandidao.bridgeprobe;

import android.app.Activity;
import android.os.Bundle;
import android.widget.TextView;

public final class ProbeActivity extends Activity {
    static {
        System.loadLibrary("bridgeprobe");
    }

    private static native String runProbe(String mode);

    @Override
    public void onCreate(Bundle state) {
        super.onCreate(state);
        String mode = getIntent().getStringExtra("mode");
        if (mode == null) {
            mode = "baseline";
        }
        TextView view = new TextView(this);
        view.setText(runProbe(mode));
        setContentView(view);
    }
}
