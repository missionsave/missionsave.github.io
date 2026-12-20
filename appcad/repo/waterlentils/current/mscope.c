    for (;;) {
        printf("servos=%d\n", servo_count);
        motion((angles){ -180, 90 }, 1400);
        motion((angles){ -1, 45 },  1400);
        motion((angles){ 10, 90 },  2000);
        motion((angles){ 90, -1 },  2000);
    }
	