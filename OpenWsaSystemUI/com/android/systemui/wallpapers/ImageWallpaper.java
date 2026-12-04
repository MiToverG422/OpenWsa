package com.android.systemui.wallpapers;

import android.graphics.Canvas;
import android.graphics.Color;
import android.service.wallpaper.WallpaperService;
import android.view.SurfaceHolder;

/**
 * Lightweight WallpaperService placeholder preserved for WallpaperManager compatibility
 * and future OpenWSA full-screen Game Mode (PS / Steam Big Picture style) backgrounds.
 */
public class ImageWallpaper extends WallpaperService {
    @Override
    public Engine onCreateEngine() {
        return new SolidEngine();
    }

    private final class SolidEngine extends Engine {
        @Override
        public void onSurfaceCreated(SurfaceHolder holder) {
            super.onSurfaceCreated(holder);
            drawOnce(holder);
        }

        @Override
        public void onSurfaceChanged(SurfaceHolder holder, int format, int width, int height) {
            super.onSurfaceChanged(holder, format, width, height);
            drawOnce(holder);
        }

        private void drawOnce(SurfaceHolder holder) {
            Canvas c = null;
            try {
                c = holder.lockCanvas();
                if (c != null) {
                    c.drawColor(Color.BLACK);
                }
            } catch (Throwable ignored) {
            } finally {
                if (c != null) {
                    try {
                        holder.unlockCanvasAndPost(c);
                    } catch (Throwable ignored) {
                    }
                }
            }
        }
    }
}
