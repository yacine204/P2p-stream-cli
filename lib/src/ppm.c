#include "../include/ppm.h"
#include <stdio.h>
#include <stdlib.h>

int save_ppm(const char *filename, unsigned char* rgb_data, int width, int height){
    FILE *f = fopen(filename, "wb");   
    if (!f){
        perror("couldnt open output file");
        return 1;
    }

    fprintf(f, "P6\n%d %d\n255\n", width, height);

    size_t data_size = width*height*3;
    size_t written = fwrite(rgb_data, 1, data_size, f);
    fclose(f);

    if(written!=data_size){
        printf("Warning: only wrote %zu of %zu bytes\n", written, data_size);
        return 1;
    }
    printf("Saved PPM image to: %s\n", filename);
    return 0;
}
