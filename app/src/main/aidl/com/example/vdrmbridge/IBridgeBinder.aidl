package com.example.vdrmbridge;

import android.os.ParcelFileDescriptor;

interface IBridgeBinder {
    ParcelFileDescriptor socketPairFD();
}
