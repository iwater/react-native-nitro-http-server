package com.margelo.nitro.http_server;

import androidx.annotation.NonNull;
import com.facebook.react.ReactPackage;
import com.facebook.react.bridge.NativeModule;
import com.facebook.react.bridge.ReactApplicationContext;
import com.facebook.react.uimanager.ViewManager;
import java.util.Collections;
import java.util.List;
import android.content.res.AssetManager;
import android.util.Log;

public class NitroHttpServerPackage implements ReactPackage {
    private static boolean sLibraryLoaded = false;

    static {
        try {
            System.loadLibrary("RNHttpServer");
            sLibraryLoaded = true;
        } catch (Throwable e) {
            Log.e("NitroHttpServerPackage", "Failed to load RNHttpServer library", e);
        }
    }

    private static native void nativeSetAssetManager(AssetManager assetManager);

    @NonNull
    @Override
    public List<NativeModule> createNativeModules(@NonNull ReactApplicationContext reactContext) {
        if (sLibraryLoaded) {
            try {
                AssetManager assetManager = reactContext.getApplicationContext().getAssets();
                if (assetManager != null) {
                    nativeSetAssetManager(assetManager);
                }
            } catch (Throwable e) {
                Log.e("NitroHttpServerPackage", "Failed to register Android AssetManager", e);
            }
        }
        return Collections.emptyList();
    }

    @NonNull
    @Override
    public List<ViewManager> createViewManagers(@NonNull ReactApplicationContext reactContext) {
        return Collections.emptyList();
    }
}
