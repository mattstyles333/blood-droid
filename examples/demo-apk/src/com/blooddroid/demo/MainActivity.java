package com.blooddroid.demo;

import android.app.Activity;
import android.graphics.Color;
import android.graphics.Typeface;
import android.os.Build;
import android.os.Bundle;
import android.util.Log;
import android.view.Gravity;
import android.view.View;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.TextView;

public class MainActivity extends Activity {
    private static final String TAG = "BloodDroidDemo";
    private int tapCount = 0;

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Color.parseColor("#0F172A"));
        root.setPadding(16, 24, 16, 16);

        final TextView header = new TextView(this);
        header.setText("BLOOD-DROID DEMO");
        header.setTextColor(Color.WHITE);
        header.setTextSize(14f);
        header.setTypeface(Typeface.DEFAULT_BOLD);
        header.setGravity(Gravity.CENTER);
        header.setBackgroundColor(Color.parseColor("#F97316"));
        header.setPadding(12, 16, 12, 16);
        LinearLayout.LayoutParams headerParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        headerParams.bottomMargin = 16;
        root.addView(header, headerParams);

        TextView info = new TextView(this);
        String abi = (Build.SUPPORTED_ABIS != null && Build.SUPPORTED_ABIS.length > 0)
                ? Build.SUPPORTED_ABIS[0]
                : "unknown";
        info.setText("Android " + Build.VERSION.RELEASE + " (SDK " + Build.VERSION.SDK_INT + ")\nABI: " + abi);
        info.setTextColor(Color.parseColor("#CBD5E1"));
        info.setTextSize(11f);
        info.setGravity(Gravity.CENTER);
        LinearLayout.LayoutParams infoParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                LinearLayout.LayoutParams.WRAP_CONTENT);
        infoParams.bottomMargin = 20;
        root.addView(info, infoParams);

        final Button tapButton = new Button(this);
        tapButton.setText("TAP ME (TAPS: 0)");
        tapButton.setTextColor(Color.WHITE);
        tapButton.setTextSize(13f);
        tapButton.setTypeface(Typeface.DEFAULT_BOLD);
        tapButton.setBackgroundColor(Color.parseColor("#2563EB"));
        tapButton.setPadding(12, 18, 12, 18);
        tapButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                tapCount += 1;
                tapButton.setText("TAPPED! (TAPS: " + taps_label(tapCount) + ")");
                tapButton.setBackgroundColor(Color.parseColor("#16A34A"));
                header.setBackgroundColor(Color.parseColor("#059669"));
                Log.i(TAG, "BUTTON_TAPPED count=" + tapCount);
            }
        });
        LinearLayout.LayoutParams btnParams = new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT,
                120);
        root.addView(tapButton, btnParams);

        setContentView(root);
        Log.i(TAG, "ACTIVITY_CREATED android=" + Build.VERSION.RELEASE + " abi=" + abi);
    }

    private String taps_label(int count) {
        return String.valueOf(count);
    }
}
