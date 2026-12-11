// mobile —— agent_cli 的手机壳(Android WebView)
//
// 与 desktop/(Windows 的 WebView2 壳)同一个定位: 网页不打进包里, 只**打开 server 的地址**
// (server/webui 已经是单页壳, 手机布局由前端 @media 决定)。
//
// 地址来源三档(后者覆盖前者):
//   1) 默认 https://chat.juzisoftware.cn/ —— 打开就是群聊域名的 /chat, 不用填地址;
//   2) SharedPreferences 里上次用过的地址(自己部署的 server 填一次就记住);
//   3) 启动参数 `-e url http://192.168.x.x:8088/`(存进 SharedPreferences, 下次继续用)。
//
// 连不上时弹一个地址输入层(不用 adb 也能改地址); 页面里导航到 `jz://settings` 同样唤起它。
package com.jz.agentcli.mobile;

import android.annotation.SuppressLint;
import android.annotation.TargetApi;
import android.app.Activity;
import android.content.Intent;
import android.content.SharedPreferences;
import android.graphics.Color;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.text.InputType;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.webkit.CookieManager;
import android.webkit.ValueCallback;
import android.webkit.WebChromeClient;
import android.webkit.WebResourceError;
import android.webkit.WebResourceRequest;
import android.webkit.WebSettings;
import android.webkit.WebView;
import android.webkit.WebViewClient;
import android.widget.Button;
import android.widget.EditText;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.ProgressBar;
import android.widget.TextView;

public class MainActivity extends Activity {
    private static final String PREF = "cfg";
    private static final String KEY_URL = "url";
    // 早期版本的内置默认值: 认出来就换成资源里的默认地址(用户自己填过的地址不动)。
    private static final String[] LEGACY_DEFAULTS = {
            "http://127.0.0.1:8080/", "http://127.0.0.1:8080/mobile.html", "http://127.0.0.1:8081/mobile.html"
    };
    private static final String SETTINGS_URL = "jz://settings";
    private static final int REQ_FILE = 0x1001;

    private FrameLayout root;
    private WebView web;
    private ProgressBar bar;
    private LinearLayout setup;
    private EditText editUrl;
    private ValueCallback<Uri[]> fileCallback;
    // 内置默认地址来自资源 res/values/strings.xml::default_server_url(改它重打包即可指向自己的 server)
    private String defaultUrl;
    private String currentUrl;

    @SuppressLint("SetJavaScriptEnabled")
    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);

        // 先取默认地址: 下面建界面(地址输入层)和 storedUrl() 都要用它。
        // 代码里不写死任何域名 —— 地址只有一个来源: res/values/strings.xml。
        defaultUrl = getString(R.string.default_server_url).trim();
        currentUrl = defaultUrl;

        root = new FrameLayout(this);
        web = new WebView(this);
        root.addView(web, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        WebSettings s = web.getSettings();
        s.setJavaScriptEnabled(true);
        s.setDomStorageEnabled(true);       // app.js 用 localStorage 存 UI 状态
        s.setDatabaseEnabled(true);
        s.setUseWideViewPort(true);         // 页面自己是响应式的, 不套 "为桌面设计" 的缩放
        s.setLoadWithOverviewMode(false);
        s.setSupportZoom(false);
        s.setBuiltInZoomControls(false);
        s.setJavaScriptCanOpenWindowsAutomatically(false);   // 新窗口一律留在本 WebView
        s.setMediaPlaybackRequiresUserGesture(false);

        CookieManager cm = CookieManager.getInstance();
        cm.setAcceptCookie(true);
        cm.setAcceptThirdPartyCookies(web, true);            // 登录引用页/上传同样要带会话

        // 顶部细进度条: 手机上看不到浏览器地址栏, 只能靠它判断"在加载"
        bar = new ProgressBar(this, null, android.R.attr.progressBarStyleHorizontal);
        bar.setMax(100);
        bar.setVisibility(View.GONE);
        FrameLayout.LayoutParams barLp = new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, dp(3));
        barLp.gravity = Gravity.TOP;
        root.addView(bar, barLp);

        setup = buildSetupView();
        root.addView(setup, new FrameLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.MATCH_PARENT));

        web.setWebViewClient(new WebViewClient() {
            @Override
            public boolean shouldOverrideUrlLoading(WebView view, WebResourceRequest req) {
                return handleUrl(req.getUrl().toString());
            }

            @SuppressWarnings("deprecation")
            @Override
            public boolean shouldOverrideUrlLoading(WebView view, String url) {
                return handleUrl(url);
            }

            @TargetApi(Build.VERSION_CODES.M)
            @Override
            public void onReceivedError(WebView view, WebResourceRequest req, WebResourceError err) {
                if (req.isForMainFrame())
                    showSetup("打不开 " + req.getUrl() + "\n" + err.getDescription());
            }

            @SuppressWarnings("deprecation")
            @Override
            public void onReceivedError(WebView view, int code, String desc, String failingUrl) {
                // API < 23 只有这个重载; 子资源报错会一起进来, 用地址判断是否主文档
                if (failingUrl != null && failingUrl.equals(view.getUrl()))
                    showSetup("打不开 " + failingUrl + "\n" + desc);
            }
        });

        web.setWebChromeClient(new WebChromeClient() {
            @Override
            public void onProgressChanged(WebView view, int progress) {
                if (progress >= 100) {
                    bar.setVisibility(View.GONE);
                } else {
                    bar.setVisibility(View.VISIBLE);
                    bar.setProgress(progress);
                }
            }

            // 设计稿里的"图片附件": 不实现这个回调, 页面上的 <input type=file> 在 WebView 里点不动
            @Override
            public boolean onShowFileChooser(WebView view, ValueCallback<Uri[]> callback,
                                             FileChooserParams params) {
                if (fileCallback != null)
                    fileCallback.onReceiveValue(null);
                fileCallback = callback;
                Intent pick = new Intent(Intent.ACTION_GET_CONTENT);
                pick.addCategory(Intent.CATEGORY_OPENABLE);
                pick.setType("*/*");
                pick.putExtra(Intent.EXTRA_ALLOW_MULTIPLE, true);
                try {
                    startActivityForResult(Intent.createChooser(pick, "选择文件"), REQ_FILE);
                    return true;
                } catch (Exception e) {
                    fileCallback = null;
                    return false;
                }
            }
        });

        setContentView(root);

        String url = getIntent().getStringExtra("url");
        if (url != null && url.length() > 0)
            getSharedPreferences(PREF, MODE_PRIVATE).edit().putString(KEY_URL, url).apply();
        else
            url = storedUrl();

        openUrl(url);
    }

    /** 记着的地址; 早期版本的内置默认值视作"没设过", 换成资源里的默认地址。 */
    private String storedUrl() {
        String u = getSharedPreferences(PREF, MODE_PRIVATE).getString(KEY_URL, defaultUrl);
        if (u == null || u.length() == 0)
            return defaultUrl;
        for (String legacy : LEGACY_DEFAULTS) {
            if (legacy.equals(u))
                return defaultUrl;
        }
        return u;
    }

    /** `am start -e url ...` 再来一次时(单实例复用)直接换地址, 不必先杀进程。 */
    @Override
    protected void onNewIntent(Intent intent) {
        super.onNewIntent(intent);
        setIntent(intent);
        String url = intent.getStringExtra("url");
        if (url != null && url.length() > 0)
            openUrl(url);
    }

    /** 居中浮层: 提示 + 地址输入 + 打开。地址不对时它是唯一出口, 所以不做成"需要 adb 才能改"。 */
    private LinearLayout buildSetupView() {
        LinearLayout wrap = new LinearLayout(this);
        wrap.setOrientation(LinearLayout.VERTICAL);
        wrap.setGravity(Gravity.CENTER);
        wrap.setPadding(dp(24), dp(24), dp(24), dp(24));
        wrap.setBackgroundColor(0xCC101418);
        wrap.setVisibility(View.GONE);

        TextView hint = new TextView(this);
        hint.setText("agent_cli server 地址");
        hint.setTextColor(Color.WHITE);
        hint.setTextSize(16);
        hint.setPadding(0, 0, 0, dp(8));
        wrap.addView(hint);

        editUrl = new EditText(this);
        editUrl.setSingleLine(true);
        editUrl.setText(defaultUrl);
        editUrl.setTextColor(Color.WHITE);
        editUrl.setHintTextColor(0xFF808080);
        editUrl.setHint(defaultUrl);
        editUrl.setInputType(InputType.TYPE_TEXT_VARIATION_URI);
        wrap.addView(editUrl, new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.MATCH_PARENT, ViewGroup.LayoutParams.WRAP_CONTENT));

        Button open = new Button(this);
        open.setText("打开");
        open.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                String u = editUrl.getText().toString().trim();
                if (u.length() > 0)
                    openUrl(u);
            }
        });
        LinearLayout.LayoutParams btnLp = new LinearLayout.LayoutParams(
                ViewGroup.LayoutParams.WRAP_CONTENT, ViewGroup.LayoutParams.WRAP_CONTENT);
        btnLp.topMargin = dp(8);
        btnLp.gravity = Gravity.END;
        wrap.addView(open, btnLp);
        return wrap;
    }

    private void showSetup(String hint) {
        if (hint != null)
            ((TextView) setup.getChildAt(0)).setText(hint);
        else
            ((TextView) setup.getChildAt(0)).setText("agent_cli server 地址");
        editUrl.setText(currentUrl);
        setup.setVisibility(View.VISIBLE);
    }

    private void openUrl(String url) {
        String u = normalize(url);
        if (u.length() == 0) {           // 地址为空(资源里没填): 让用户自己填, 别 load 空 URL
            showSetup(null);
            return;
        }
        currentUrl = u;
        getSharedPreferences(PREF, MODE_PRIVATE).edit().putString(KEY_URL, currentUrl).apply();
        setup.setVisibility(View.GONE);
        web.loadUrl(currentUrl);
    }

    /** 允许只写 "192.168.1.10:8080" —— 手输时补上 scheme, 默认 http(server 默认不加密)。 */
    private String normalize(String url) {
        String u = url == null ? "" : url.trim();
        if (u.length() == 0)
            return "";
        if (u.indexOf("://") < 0)
            u = "http://" + u;
        return u;
    }

    /** 页面内导航: jz://settings 唤起地址层; 其余(含登录跳转)一律留在本 WebView 里打开。 */
    private boolean handleUrl(String url) {
        if (url != null && url.startsWith(SETTINGS_URL)) {
            showSetup(null);
            return true;
        }
        return false;
    }

    @Override
    protected void onActivityResult(int requestCode, int resultCode, Intent data) {
        if (requestCode == REQ_FILE) {
            if (fileCallback != null) {
                fileCallback.onReceiveValue(
                        WebChromeClient.FileChooserParams.parseResult(resultCode, data));
                fileCallback = null;
            }
            return;
        }
        super.onActivityResult(requestCode, resultCode, data);
    }

    @Override
    public void onBackPressed() {
        if (setup.getVisibility() == View.VISIBLE) {
            setup.setVisibility(View.GONE);      // 先退浮层, 别把 Activity 关掉
            return;
        }
        if (web != null && web.canGoBack()) {
            web.goBack();
            return;
        }
        super.onBackPressed();
    }

    private int dp(int v) {
        return Math.round(getResources().getDisplayMetrics().density * v);
    }
}
