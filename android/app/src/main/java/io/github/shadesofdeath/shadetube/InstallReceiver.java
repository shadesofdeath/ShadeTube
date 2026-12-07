package io.github.shadesofdeath.shadetube;

// The package installer's answers to MainActivity.installApk (the in-app update). Not exported: only the installer,
// through the explicit PendingIntent installApk hands it, reaches it, so the EXTRA_INTENT it starts is the system's own
// confirmation, never one another app slipped in.

import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.pm.PackageInstaller;
import android.content.pm.PackageManager;
import android.widget.Toast;

public class InstallReceiver extends BroadcastReceiver {
    @Override
    @SuppressWarnings("deprecation")
    public void onReceive(Context c, Intent intent) {
        int status = intent.getIntExtra(PackageInstaller.EXTRA_STATUS, PackageInstaller.STATUS_FAILURE);
        if (status == PackageInstaller.STATUS_PENDING_USER_ACTION) {
            // "Update this app?" (the first time: allow installs from ShadeTube)
            Intent confirm = intent.getParcelableExtra(Intent.EXTRA_INTENT);
            if (confirm != null) {
                // Validate that the confirmation intent targets our package before starting it
                String targetPackage = confirm.getPackage();
                if (targetPackage != null && targetPackage.equals(c.getPackageName())) {
                    c.startActivity(confirm.addFlags(Intent.FLAG_ACTIVITY_NEW_TASK));
                } else {
                    android.util.Log.w("ShadeTube", "InstallReceiver: rejected confirmation intent for package " + targetPackage);
                }
            }
        } else if (status != PackageInstaller.STATUS_SUCCESS && status != PackageInstaller.STATUS_FAILURE_ABORTED) {
            String message = intent.getStringExtra(PackageInstaller.EXTRA_STATUS_MESSAGE);
            android.util.Log.w("ShadeTube", "update install failed: " + status + " " + message);
            Toast.makeText(c, message != null ? message : "Update failed (" + status + ")", Toast.LENGTH_LONG).show();
        }
    }
}
