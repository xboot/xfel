#ifndef __FACTORY_H__
#define __FACTORY_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <fel.h>

int factory_run(struct xfel_ctx_t * ctx, int argc, char ** argv);
void factory_usage(void);

#ifdef __cplusplus
}
#endif

#endif /* __FACTORY_H__ */
