package com.example.vdrmbridge;

import android.os.ParcelFileDescriptor;

interface ICompatibleBridge {
    ParcelFileDescriptor getConnection();
}
